mod updater;
mod v4l2;

use chrono::Local;
use eframe::egui;
use std::collections::VecDeque;
use std::fs::{self, File};
use std::io::{BufWriter, Read};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

const APP_VERSION: &str = "0.2.2";
const PREVIEW_SYNC_TOOLTIP: &str = "Delays ONLY local preview video to match Bluetooth A2DP speakers (~150-200 ms). Does not affect OBS, recordings, or 0 ms HDMI passthrough.";

struct SharedFrame {
    image: Option<Arc<egui::ColorImage>>,
    seq: u64,
    host_delay_ms: f32,
    active_node: Option<String>,
    error: Option<String>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum PreviewRes {
    Native,
    P1080,
    P720,
    P480,
    Vesa1920x1200,
    Vesa1600x900,
    Vesa1280x1024,
    Vesa1024x768,
    Vesa800x600,
    Vesa640x480,
}

impl PreviewRes {
    const ALL: [Self; 10] = [
        Self::Native,
        Self::P1080,
        Self::P720,
        Self::P480,
        Self::Vesa1920x1200,
        Self::Vesa1600x900,
        Self::Vesa1280x1024,
        Self::Vesa1024x768,
        Self::Vesa800x600,
        Self::Vesa640x480,
    ];

    fn label(self) -> &'static str {
        match self {
            Self::Native => "Native",
            Self::P1080 => "1920x1080",
            Self::P720 => "1280x720",
            Self::P480 => "720x480",
            Self::Vesa1920x1200 => "1920x1200 (VESA)",
            Self::Vesa1600x900 => "1600x900 (VESA)",
            Self::Vesa1280x1024 => "1280x1024 (VESA)",
            Self::Vesa1024x768 => "1024x768 (VESA)",
            Self::Vesa800x600 => "800x600 (VESA)",
            Self::Vesa640x480 => "640x480 (VESA)",
        }
    }

    fn key(self) -> &'static str {
        match self {
            Self::Native => "native",
            Self::P1080 => "1920x1080",
            Self::P720 => "1280x720",
            Self::P480 => "720x480",
            Self::Vesa1920x1200 => "1920x1200",
            Self::Vesa1600x900 => "1600x900",
            Self::Vesa1280x1024 => "1280x1024",
            Self::Vesa1024x768 => "1024x768",
            Self::Vesa800x600 => "800x600",
            Self::Vesa640x480 => "640x480",
        }
    }

    fn from_key(s: &str) -> Self {
        match s.trim() {
            "1920x1080" => Self::P1080,
            "1280x720" => Self::P720,
            "720x480" => Self::P480,
            "1920x1200" => Self::Vesa1920x1200,
            "1600x900" => Self::Vesa1600x900,
            "1280x1024" => Self::Vesa1280x1024,
            "1024x768" => Self::Vesa1024x768,
            "800x600" => Self::Vesa800x600,
            "640x480" => Self::Vesa640x480,
            _ => Self::Native,
        }
    }

    fn dims(self, src_w: u32, src_h: u32) -> (u32, u32) {
        match self {
            Self::Native => {
                if src_w > 0 && src_h > 0 {
                    (src_w, src_h)
                } else {
                    (1280, 720)
                }
            }
            Self::P1080 => (1920, 1080),
            Self::P720 => (1280, 720),
            Self::P480 => (720, 480),
            Self::Vesa1920x1200 => (1920, 1200),
            Self::Vesa1600x900 => (1600, 900),
            Self::Vesa1280x1024 => (1280, 1024),
            Self::Vesa1024x768 => (1024, 768),
            Self::Vesa800x600 => (800, 600),
            Self::Vesa640x480 => (640, 480),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum VideoEncoder {
    HardwareH264,
    GpuVaapi,
    GpuNvenc,
    SoftwareX264,
}

impl VideoEncoder {
    fn label(self) -> &'static str {
        match self {
            Self::HardwareH264 => "Hardware H.264 (Card, ~1% CPU)",
            Self::GpuVaapi => "GPU VA-API",
            Self::GpuNvenc => "GPU NVENC",
            Self::SoftwareX264 => "Software x264",
        }
    }

    fn key(self) -> &'static str {
        match self {
            Self::HardwareH264 => "hw_h264",
            Self::GpuVaapi => "vaapi",
            Self::GpuNvenc => "nvenc",
            Self::SoftwareX264 => "x264",
        }
    }

    fn from_key(s: &str) -> Self {
        match s.trim() {
            "vaapi" => Self::GpuVaapi,
            "nvenc" => Self::GpuNvenc,
            "x264" => Self::SoftwareX264,
            _ => Self::HardwareH264,
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum FlashbackDuration {
    Sec15,
    Sec30,
    Sec60,
    Min2,
    Min5,
}

impl FlashbackDuration {
    const ALL: [Self; 5] = [
        Self::Sec15,
        Self::Sec30,
        Self::Sec60,
        Self::Min2,
        Self::Min5,
    ];

    fn secs(self) -> u32 {
        match self {
            Self::Sec15 => 15,
            Self::Sec30 => 30,
            Self::Sec60 => 60,
            Self::Min2 => 120,
            Self::Min5 => 300,
        }
    }

    fn label(self) -> &'static str {
        match self {
            Self::Sec15 => "15s",
            Self::Sec30 => "30s",
            Self::Sec60 => "60s",
            Self::Min2 => "2m",
            Self::Min5 => "5m",
        }
    }

    fn from_secs(v: u32) -> Self {
        match v {
            15 => Self::Sec15,
            60 => Self::Sec60,
            120 => Self::Min2,
            300 => Self::Min5,
            _ => Self::Sec30,
        }
    }

    /// Number of 5-second segments to keep (+1 so full target duration is finalized).
    fn max_files(self) -> u32 {
        (self.secs() / 5) + 1
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum ConsolePreset {
    Auto,
    WiiGameCube,
    SwitchPs4,
    RetroUpscaler,
    PcCapture,
}

impl ConsolePreset {
    const ALL: [Self; 5] = [
        Self::Auto,
        Self::WiiGameCube,
        Self::SwitchPs4,
        Self::RetroUpscaler,
        Self::PcCapture,
    ];

    fn label(self) -> &'static str {
        match self {
            Self::Auto => "Auto",
            Self::WiiGameCube => "Wii / GameCube (4:3 + Crop)",
            Self::SwitchPs4 => "Switch / PS4 (Limited 16:9)",
            Self::RetroUpscaler => "Retro Upscaler (Pixel-Sharp)",
            Self::PcCapture => "PC Capture (Full RGB)",
        }
    }
}

const ASPECT_LABELS: [&str; 4] = ["Stretch", "Keep Aspect", "Force 4:3", "Force 16:9"];
const SCALE_LABELS: [&str; 2] = ["Nearest (Pixel-Sharp)", "Bilinear (Smooth)"];
const DEINT_LABELS: [&str; 3] = ["Card Hardware", "Raw Interlaced", "Host Linear Blend"];
const NOSIG_LABELS: [&str; 3] = ["Classic Banner", "Solid Black", "SMPTE Color Bars"];
const RGB_RANGE_LABELS: [&str; 3] = ["Auto", "Limited (16-235)", "Full (0-255)"];
const COLOR_MATRIX_LABELS: [&str; 3] = ["Auto", "BT.601 (SD)", "BT.709 (HD)"];
const INPUT_CSC_LABELS: [&str; 3] = ["Auto", "Force RGB->YUV", "Force YUV Bypass"];
const TX_COLOR_LABELS: [&str; 3] = ["Auto", "RGB444", "YUV422"];

fn gst_has_element(name: &str) -> bool {
    Command::new("gst-inspect-1.0")
        .arg(name)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

fn find_audio_source() -> Option<String> {
    let out = Command::new("pactl")
        .args(["list", "short", "sources"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
        .ok()?;
    let txt = String::from_utf8_lossy(&out.stdout);
    for line in txt.lines() {
        if line.contains("06_00.0") || line.contains("mz0380") || line.contains("HD60") {
            if let Some(name) = line.split_whitespace().nth(1) {
                return Some(name.to_string());
            }
        }
    }
    None
}

fn truncate_label(s: &str, max_chars: usize) -> String {
    let count = s.chars().count();
    if count <= max_chars {
        s.to_string()
    } else {
        let kept: String = s.chars().take(max_chars.saturating_sub(3)).collect();
        format!("{kept}...")
    }
}

fn friendly_sink_fallback(name: &str) -> String {
    name.strip_prefix("alsa_output.")
        .unwrap_or(name)
        .replace(['_', '.'], " ")
}

fn list_audio_sinks() -> Vec<(String, String)> {
    let mut sinks: Vec<(String, String)> = Vec::new();

    if let Ok(out) = Command::new("pactl")
        .args(["list", "sinks"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    {
        if out.status.success() {
            let txt = String::from_utf8_lossy(&out.stdout);
            let mut cur_name: Option<String> = None;
            let mut cur_desc: Option<String> = None;

            let flush = |sinks: &mut Vec<(String, String)>,
                         name: &mut Option<String>,
                         desc: &mut Option<String>| {
                if let Some(n) = name.take() {
                    let d = desc
                        .take()
                        .filter(|s| !s.is_empty())
                        .unwrap_or_else(|| friendly_sink_fallback(&n));
                    sinks.push((n, d));
                } else {
                    *desc = None;
                }
            };

            for line in txt.lines() {
                if line.starts_with("Sink #") {
                    flush(&mut sinks, &mut cur_name, &mut cur_desc);
                    continue;
                }
                let trimmed = line.trim();
                if cur_name.is_none() {
                    if let Some(rest) = trimmed.strip_prefix("Name:") {
                        let val = rest.trim();
                        if !val.is_empty() {
                            cur_name = Some(val.to_string());
                        }
                        continue;
                    }
                }
                if cur_desc.is_none() {
                    if let Some(rest) = trimmed.strip_prefix("Description:") {
                        let val = rest.trim();
                        if !val.is_empty() {
                            cur_desc = Some(val.to_string());
                        }
                    }
                }
            }
            flush(&mut sinks, &mut cur_name, &mut cur_desc);
        }
    }

    if !sinks.is_empty() {
        return sinks;
    }

    // Fallback to `pactl list short sinks` if detailed output was unavailable
    if let Ok(out) = Command::new("pactl")
        .args(["list", "short", "sinks"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    {
        let txt = String::from_utf8_lossy(&out.stdout);
        for line in txt.lines() {
            let Some(name) = line.split_whitespace().nth(1) else {
                continue;
            };
            sinks.push((name.to_string(), friendly_sink_fallback(name)));
        }
    }
    sinks
}

fn get_default_audio_sink() -> String {
    if let Ok(out) = Command::new("pactl")
        .args(["get-default-sink"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    {
        if out.status.success() {
            let name = String::from_utf8_lossy(&out.stdout).trim().to_string();
            if !name.is_empty() {
                return name;
            }
        }
    }
    if let Ok(out) = Command::new("pactl")
        .args(["info"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    {
        if out.status.success() {
            let txt = String::from_utf8_lossy(&out.stdout);
            for line in txt.lines() {
                if let Some(rest) = line.trim().strip_prefix("Default Sink:") {
                    let name = rest.trim();
                    if !name.is_empty() {
                        return name.to_string();
                    }
                }
            }
        }
    }
    String::new()
}

fn list_mic_sources() -> Vec<(String, String)> {
    let mut mics = Vec::new();
    let Ok(out) = Command::new("pactl")
        .args(["list", "short", "sources"])
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .output()
    else {
        return mics;
    };
    let txt = String::from_utf8_lossy(&out.stdout);
    for line in txt.lines() {
        let Some(name) = line.split_whitespace().nth(1) else {
            continue;
        };
        if name.ends_with(".monitor")
            || name.contains("06_00.0")
            || name.contains("mz0380")
            || name.contains("HD60")
        {
            continue;
        }
        let label = name
            .strip_prefix("alsa_input.")
            .unwrap_or(name)
            .replace(['_', '.'], " ");
        let short = if label.len() > 34 {
            format!("{}...", &label[..31])
        } else {
            label
        };
        mics.push((name.to_string(), short));
    }
    mics
}

fn pick_flashback_dir() -> PathBuf {
    let shm = Path::new("/dev/shm");
    if shm.is_dir() {
        let dir = shm.join("hd60-flashback");
        if fs::create_dir_all(&dir).is_ok() {
            return dir;
        }
    }
    let fallback = PathBuf::from("/tmp/hd60-flashback");
    let _ = fs::create_dir_all(&fallback);
    fallback
}

fn xdg_config_root() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME") {
        if !xdg.trim().is_empty() {
            return PathBuf::from(xdg);
        }
    }
    let home = std::env::var("HOME").unwrap_or_else(|_| "/tmp".into());
    PathBuf::from(home).join(".config")
}

fn config_path() -> PathBuf {
    xdg_config_root().join("hd60-studio").join("settings.ini")
}

fn autostart_desktop_path() -> PathBuf {
    xdg_config_root()
        .join("autostart")
        .join("hd60-studio-restore.desktop")
}

/// Register a silent XDG login autostart entry (`hd60-studio --apply-only`) so saved
/// picture, color, crop, encoder, and passthrough settings survive reboots automatically
/// even when the user only opens OBS.
fn install_login_restore() {
    let Ok(exe) = std::env::current_exe() else {
        return;
    };
    let exe = fs::canonicalize(&exe).unwrap_or(exe);
    let Some(exe_str) = exe.to_str() else {
        return;
    };
    let desktop_path = autostart_desktop_path();
    if let Some(parent) = desktop_path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let escaped = exe_str
        .replace('\\', "\\\\")
        .replace('"', "\\\"")
        .replace('$', "\\$")
        .replace('`', "\\`");
    let entry = format!(
        "[Desktop Entry]\n\
         Type=Application\n\
         Name=Elgato HD60 Pro Settings Restore\n\
         Comment=Re-apply saved HD60 Pro picture, color, crop, and passthrough settings on login\n\
         Exec=\"{escaped}\" --apply-only\n\
         Terminal=false\n\
         NoDisplay=true\n\
         X-GNOME-Autostart-enabled=true\n"
    );
    let _ = fs::write(desktop_path, entry);
}

/// Headless fast-path (`hd60-studio --apply-only`) invoked automatically at login.
/// Loads `settings.ini` and pushes all card-level V4L2 controls + overscan crop to the
/// `mz0380` driver without initializing a GUI or opening any capture stream (~10 ms).
fn apply_saved_settings_headless() {
    let Ok(txt) = fs::read_to_string(config_path()) else {
        return;
    };

    // Wait briefly in case desktop login raced module probe on a fast NVMe boot.
    let mut status = v4l2::read_card_status();
    for _ in 0..20 {
        if !status.nodes.is_empty() {
            break;
        }
        thread::sleep(Duration::from_millis(150));
        status = v4l2::read_card_status();
    }
    let Some(dev) = status.nodes.first().cloned() else {
        return;
    };

    let mut crop_left: Option<u32> = None;
    let mut crop_right: Option<u32> = None;
    let mut crop_top: Option<u32> = None;
    let mut crop_bottom: Option<u32> = None;

    for raw_line in txt.lines() {
        let line = raw_line.trim();
        if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
            continue;
        }
        let Some((k, v)) = line.split_once('=') else {
            continue;
        };
        let k = k.trim();
        let v = v.trim();
        match k {
            "brightness" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_BRIGHTNESS, x.clamp(-128, 127));
                }
            }
            "contrast" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_CONTRAST, x.clamp(0, 255));
                }
            }
            "saturation" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_SATURATION, x.clamp(0, 255));
                }
            }
            "hue" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_HUE, x.clamp(-180, 180));
                }
            }
            "bitrate_mbps" => {
                if let Ok(x) = v.parse::<f32>() {
                    let bps = (x.clamp(0.5, 60.0) * 1_000_000.0).round() as i32;
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_MPEG_VIDEO_BITRATE, bps);
                }
            }
            "gop" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_MPEG_VIDEO_GOP_SIZE, x.clamp(1, 255));
                }
            }
            "hflip" => {
                let on = i32::from(v == "1" || v == "true");
                let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_HFLIP, on);
            }
            "vflip" => {
                let on = i32::from(v == "1" || v == "true");
                let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_VFLIP, on);
            }
            "rgb_range" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::V4L2_CID_DV_RX_RGB_RANGE, x.clamp(0, 2));
                }
            }
            "color_matrix" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_COLOR_MATRIX, x.clamp(0, 2));
                }
            }
            "input_csc" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_INPUT_CSC, x.clamp(0, 2));
                }
            }
            "scale_filter" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_SCALE_FILTER, x.clamp(0, 1));
                }
            }
            "aspect_mode" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_ASPECT_MODE, x.clamp(0, 3));
                }
            }
            "deinterlace_mode" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_DEINTERLACE, x.clamp(0, 2));
                }
            }
            "no_signal_pattern" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_NO_SIGNAL_PATTERN, x.clamp(0, 2));
                }
            }
            "tx_video_enable" => {
                let on = i32::from(v == "1" || v == "true");
                let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_TX_VIDEO_ENABLE, on);
            }
            "tx_audio_enable" => {
                let on = i32::from(v == "1" || v == "true");
                let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_TX_AUDIO_ENABLE, on);
            }
            "tx_color_mode" => {
                if let Ok(x) = v.parse::<i32>() {
                    let _ = v4l2::set_ctrl(&dev, v4l2::MZ0380_CID_TX_COLOR_MODE, x.clamp(0, 2));
                }
            }
            "crop_left" => crop_left = v.parse::<u32>().ok().map(|x| x.min(200)),
            "crop_right" => crop_right = v.parse::<u32>().ok().map(|x| x.min(200)),
            "crop_top" => crop_top = v.parse::<u32>().ok().map(|x| x.min(200)),
            "crop_bottom" => crop_bottom = v.parse::<u32>().ok().map(|x| x.min(200)),
            _ => {}
        }
    }

    let cl = crop_left.unwrap_or(0);
    let cr = crop_right.unwrap_or(0);
    let ct = crop_top.unwrap_or(0);
    let cb = crop_bottom.unwrap_or(0);
    if cl > 0 || cr > 0 || ct > 0 || cb > 0 {
        let sw = if status.source_w > 0 {
            status.source_w
        } else {
            1920
        };
        let sh = if status.source_h > 0 {
            status.source_h
        } else {
            1080
        };
        let left = (cl & !1).min(sw.saturating_sub(64));
        let top = (ct & !1).min(sh.saturating_sub(64));
        let width = sw
            .saturating_sub(left)
            .saturating_sub(cr & !1)
            .max(64)
            & !1;
        let height = sh
            .saturating_sub(top)
            .saturating_sub(cb & !1)
            .max(64)
            & !1;
        let rect = v4l2::CropRect {
            left: left as i32,
            top: top as i32,
            width,
            height,
        };
        for node in &status.nodes {
            if !v4l2::is_substream_node(node) {
                let _ = v4l2::set_crop(node, rect);
            }
        }
    }
}

struct AudioMeter {
    peak_l: Arc<AtomicU32>,
    peak_r: Arc<AtomicU32>,
    db_l: Arc<AtomicU32>,
    db_r: Arc<AtomicU32>,
    active: Arc<AtomicBool>,
    stop: Arc<AtomicBool>,
    child_pid: Arc<AtomicI32>,
    thread: Option<JoinHandle<()>>,
}

impl AudioMeter {
    fn start() -> Self {
        let peak_l = Arc::new(AtomicU32::new(0.0_f32.to_bits()));
        let peak_r = Arc::new(AtomicU32::new(0.0_f32.to_bits()));
        let db_l = Arc::new(AtomicU32::new((-60.0_f32).to_bits()));
        let db_r = Arc::new(AtomicU32::new((-60.0_f32).to_bits()));
        let active = Arc::new(AtomicBool::new(false));
        let stop = Arc::new(AtomicBool::new(false));
        let child_pid = Arc::new(AtomicI32::new(0));

        let pl = Arc::clone(&peak_l);
        let pr = Arc::clone(&peak_r);
        let dl = Arc::clone(&db_l);
        let dr = Arc::clone(&db_r);
        let act = Arc::clone(&active);
        let stp = Arc::clone(&stop);
        let pid_slot = Arc::clone(&child_pid);

        let handle = thread::spawn(move || {
            let mut smooth_l = 0.0_f32;
            let mut smooth_r = 0.0_f32;
            let mut buf = [0u8; 3840]; // 20 ms stereo S16LE @ 48 kHz

            while !stp.load(Ordering::Relaxed) {
                let Some(src) = find_audio_source() else {
                    act.store(false, Ordering::Relaxed);
                    smooth_l = 0.0;
                    smooth_r = 0.0;
                    pl.store(0.0_f32.to_bits(), Ordering::Relaxed);
                    pr.store(0.0_f32.to_bits(), Ordering::Relaxed);
                    dl.store((-60.0_f32).to_bits(), Ordering::Relaxed);
                    dr.store((-60.0_f32).to_bits(), Ordering::Relaxed);
                    for _ in 0..20 {
                        if stp.load(Ordering::Relaxed) {
                            return;
                        }
                        thread::sleep(Duration::from_millis(100));
                    }
                    continue;
                };

                let spawned = Command::new("parec")
                    .args([
                        &format!("--device={src}"),
                        "--format=s16le",
                        "--rate=48000",
                        "--channels=2",
                        "--latency-msec=15",
                    ])
                    .stdin(Stdio::null())
                    .stdout(Stdio::piped())
                    .stderr(Stdio::null())
                    .spawn()
                    .or_else(|_| {
                        Command::new("pw-record")
                            .args([
                                &format!("--target={src}"),
                                "--format=s16",
                                "--rate=48000",
                                "--channels=2",
                                "--latency=15ms",
                                "-",
                            ])
                            .stdin(Stdio::null())
                            .stdout(Stdio::piped())
                            .stderr(Stdio::null())
                            .spawn()
                    });

                let Ok(mut child) = spawned else {
                    act.store(false, Ordering::Relaxed);
                    for _ in 0..20 {
                        if stp.load(Ordering::Relaxed) {
                            return;
                        }
                        thread::sleep(Duration::from_millis(100));
                    }
                    continue;
                };

                pid_slot.store(child.id() as i32, Ordering::SeqCst);
                if let Some(mut stdout) = child.stdout.take() {
                    act.store(true, Ordering::Relaxed);
                    while !stp.load(Ordering::Relaxed) {
                        match stdout.read(&mut buf) {
                            Ok(0) | Err(_) => break,
                            Ok(n) => {
                                let frames = n / 4;
                                if frames == 0 {
                                    continue;
                                }
                                let mut max_l: i32 = 0;
                                let mut max_r: i32 = 0;
                                for chunk in buf[..frames * 4].chunks_exact(4) {
                                    let l = i16::from_le_bytes([chunk[0], chunk[1]]) as i32;
                                    let r = i16::from_le_bytes([chunk[2], chunk[3]]) as i32;
                                    max_l = max_l.max(l.abs());
                                    max_r = max_r.max(r.abs());
                                }
                                let lin_l = (max_l as f32 / 32768.0).clamp(0.0, 1.0);
                                let lin_r = (max_r as f32 / 32768.0).clamp(0.0, 1.0);
                                let cur_db_l = if lin_l > 0.001 {
                                    (20.0 * lin_l.log10()).clamp(-60.0, 0.0)
                                } else {
                                    -60.0
                                };
                                let cur_db_r = if lin_r > 0.001 {
                                    (20.0 * lin_r.log10()).clamp(-60.0, 0.0)
                                } else {
                                    -60.0
                                };
                                let norm_l = ((cur_db_l + 60.0) / 60.0).clamp(0.0, 1.0);
                                let norm_r = ((cur_db_r + 60.0) / 60.0).clamp(0.0, 1.0);
                                smooth_l = norm_l.max(smooth_l * 0.85);
                                smooth_r = norm_r.max(smooth_r * 0.85);

                                pl.store(smooth_l.to_bits(), Ordering::Relaxed);
                                pr.store(smooth_r.to_bits(), Ordering::Relaxed);
                                dl.store(cur_db_l.to_bits(), Ordering::Relaxed);
                                dr.store(cur_db_r.to_bits(), Ordering::Relaxed);
                            }
                        }
                    }
                }
                pid_slot.store(0, Ordering::SeqCst);
                let _ = child.kill();
                let _ = child.wait();
                act.store(false, Ordering::Relaxed);
                for _ in 0..10 {
                    if stp.load(Ordering::Relaxed) {
                        return;
                    }
                    thread::sleep(Duration::from_millis(100));
                }
            }
        });

        Self {
            peak_l,
            peak_r,
            db_l,
            db_r,
            active,
            stop,
            child_pid,
            thread: Some(handle),
        }
    }

    fn levels(&self) -> (f32, f32, f32, f32, bool) {
        (
            f32::from_bits(self.peak_l.load(Ordering::Relaxed)),
            f32::from_bits(self.peak_r.load(Ordering::Relaxed)),
            f32::from_bits(self.db_l.load(Ordering::Relaxed)),
            f32::from_bits(self.db_r.load(Ordering::Relaxed)),
            self.active.load(Ordering::Relaxed),
        )
    }
}

impl Drop for AudioMeter {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        let pid = self.child_pid.swap(0, Ordering::SeqCst);
        if pid > 0 {
            unsafe {
                libc::kill(pid as libc::pid_t, libc::SIGKILL);
            }
        }
        if let Some(h) = self.thread.take() {
            let _ = h.join();
        }
    }
}

fn draw_vu_meter(
    ui: &mut egui::Ui,
    peak_l: f32,
    peak_r: f32,
    db_l: f32,
    db_r: f32,
    active: bool,
) {
    let size = egui::vec2(106.0, 20.0);
    let (rect, resp) = ui.allocate_exact_size(size, egui::Sense::hover());
    let painter = ui.painter();

    painter.rect_filled(rect, 3.0, egui::Color32::from_rgb(24, 24, 30));
    painter.rect_stroke(
        rect,
        3.0,
        egui::Stroke::new(1.0, egui::Color32::from_rgb(65, 68, 78)),
        egui::StrokeKind::Inside,
    );

    let bar_x0 = rect.min.x + 12.0;
    let bar_w = (rect.max.x - bar_x0 - 3.0).max(1.0);
    let rows = [
        ("L", peak_l, rect.min.y + 3.0, 6.0_f32),
        ("R", peak_r, rect.min.y + 11.0, 6.0_f32),
    ];

    for (tag, level, y, h) in rows {
        painter.text(
            egui::pos2(rect.min.x + 3.0, y + h * 0.5),
            egui::Align2::LEFT_CENTER,
            tag,
            egui::FontId::monospace(8.5),
            if active {
                egui::Color32::from_rgb(175, 185, 200)
            } else {
                egui::Color32::from_rgb(95, 95, 105)
            },
        );

        let bg = egui::Rect::from_min_size(egui::pos2(bar_x0, y), egui::vec2(bar_w, h));
        painter.rect_filled(bg, 1.0, egui::Color32::from_rgb(38, 40, 48));

        let fill = level.clamp(0.0, 1.0);
        if fill > 0.005 {
            let green_end = fill.min(0.70);
            let r_g = egui::Rect::from_min_size(
                egui::pos2(bar_x0, y),
                egui::vec2(bar_w * green_end, h),
            );
            painter.rect_filled(r_g, 1.0, egui::Color32::from_rgb(70, 210, 110));

            if fill > 0.70 {
                let y_start = bar_x0 + bar_w * 0.70;
                let y_len = bar_w * (fill.min(0.90) - 0.70);
                let r_y = egui::Rect::from_min_size(egui::pos2(y_start, y), egui::vec2(y_len, h));
                painter.rect_filled(r_y, 0.0, egui::Color32::from_rgb(235, 195, 55));
            }
            if fill > 0.90 {
                let r_start = bar_x0 + bar_w * 0.90;
                let r_len = bar_w * (fill - 0.90);
                let r_r = egui::Rect::from_min_size(egui::pos2(r_start, y), egui::vec2(r_len, h));
                painter.rect_filled(r_r, 0.0, egui::Color32::from_rgb(235, 65, 65));
            }
        }
    }

    resp.on_hover_text(if active {
        format!("Game Audio Peak\nL: {db_l:.1} dBFS\nR: {db_r:.1} dBFS")
    } else {
        "Game Audio VU Meter (waiting for PipeWire source)".into()
    });
}

struct Hd60StudioApp {
    status: v4l2::CardStatus,
    last_status_poll: Instant,

    preview_node: String,
    record_node: String,
    flashback_node: String,
    preview_res: PreviewRes,
    active_preview_dims: (u32, u32),

    egui_ctx: egui::Context,
    shared: Arc<Mutex<SharedFrame>>,
    capture_stop: Arc<AtomicBool>,
    capture_thread: Option<JoinHandle<()>>,
    texture: Option<egui::TextureHandle>,
    last_frame: Option<Arc<egui::ColorImage>>,
    last_tex_seq: u64,
    host_delay_ms: f32,
    preview_delay_ms: u32,
    preview_delay_queue: VecDeque<(Instant, Arc<egui::ColorImage>)>,

    // Detected GPU encoder availability
    vaapi_elem: Option<&'static str>,
    has_nvenc: bool,
    available_encoders: Vec<VideoEncoder>,

    // Encoder & Audio settings
    encoder: VideoEncoder,
    bitrate_mbps: f32,
    gop: i32,
    audio_sync_ms: i32,
    separate_mic_track: bool,
    mic_sources: Vec<(String, String)>,
    selected_mic: String,

    // Picture, Retro, Color & Passthrough controls
    brightness: i32,
    contrast: i32,
    saturation: i32,
    hue: i32,
    aspect_mode: i32,
    scale_filter: i32,
    deinterlace_mode: i32,
    no_signal_pattern: i32,
    hflip: bool,
    vflip: bool,
    crop_left: u32,
    crop_right: u32,
    crop_top: u32,
    crop_bottom: u32,
    rgb_range: i32,
    color_matrix: i32,
    input_csc: i32,
    tx_video_enable: bool,
    tx_audio_enable: bool,
    tx_color_mode: i32,

    show_controls: bool,
    show_stream_panel: bool,

    // Active child processes
    rec_child: Option<Child>,
    rec_started: Option<Instant>,
    rec_path: Option<PathBuf>,

    flashback_child: Option<Child>,
    flashback_dir: PathBuf,
    flashback_duration: FlashbackDuration,
    flashback_has_audio: bool,
    flashback_saving: Arc<AtomicBool>,

    audio_child: Option<Child>,
    audio_listening: bool,
    audio_sinks: Vec<(String, String)>,
    default_audio_sink: String,
    monitor_sink: String,
    audio_meter: AudioMeter,

    stream_child: Option<Child>,
    stream_url: String,
    stream_key: String,

    toast: String,
    bg_toast: Arc<Mutex<Option<String>>>,
    settings_dirty: Option<Instant>,

    // In-app driver installer & GitHub updater
    driver_info: updater::DriverInstallInfo,
    update_check: Arc<Mutex<updater::UpdateCheckState>>,
    install_job: Arc<Mutex<updater::InstallJobState>>,
    show_driver_modal: bool,
}

impl Hd60StudioApp {
    fn new(egui_ctx: egui::Context) -> Self {
        let driver_info = updater::detect_installed_driver();
        let status = v4l2::read_card_status();
        let (preview_node, record_node, flashback_node) = v4l2::pick_free_nodes(&status);

        let vaapi_elem = if gst_has_element("vah264enc") {
            Some("vah264enc")
        } else if gst_has_element("vaapih264enc") {
            Some("vaapih264enc")
        } else {
            None
        };
        let has_nvenc = gst_has_element("nvh264enc");
        let mut available_encoders = vec![VideoEncoder::HardwareH264];
        if vaapi_elem.is_some() {
            available_encoders.push(VideoEncoder::GpuVaapi);
        }
        if has_nvenc {
            available_encoders.push(VideoEncoder::GpuNvenc);
        }
        available_encoders.push(VideoEncoder::SoftwareX264);

        let brightness = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_BRIGHTNESS).unwrap_or(0);
        let contrast = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_CONTRAST).unwrap_or(128);
        let saturation = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_SATURATION).unwrap_or(128);
        let hue = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_HUE).unwrap_or(0);
        let hflip = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_HFLIP).unwrap_or(0) != 0;
        let vflip = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_VFLIP).unwrap_or(0) != 0;
        let bitrate = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_MPEG_VIDEO_BITRATE)
            .unwrap_or(12_000_000) as f32
            / 1_000_000.0;
        let gop = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_MPEG_VIDEO_GOP_SIZE).unwrap_or(32);
        let rgb_range = v4l2::get_ctrl(&preview_node, v4l2::V4L2_CID_DV_RX_RGB_RANGE).unwrap_or(0);
        let color_matrix =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_COLOR_MATRIX).unwrap_or(0);
        let input_csc = v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_INPUT_CSC).unwrap_or(0);
        let scale_filter =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_SCALE_FILTER).unwrap_or(1);
        let aspect_mode = v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_ASPECT_MODE).unwrap_or(1);
        let deinterlace_mode =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_DEINTERLACE).unwrap_or(0);
        let no_signal_pattern =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_NO_SIGNAL_PATTERN).unwrap_or(0);
        let tx_video_enable =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_TX_VIDEO_ENABLE).unwrap_or(1) != 0;
        let tx_audio_enable =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_TX_AUDIO_ENABLE).unwrap_or(1) != 0;
        let tx_color_mode =
            v4l2::get_ctrl(&preview_node, v4l2::MZ0380_CID_TX_COLOR_MODE).unwrap_or(0);

        let (mut crop_left, mut crop_right, mut crop_top, mut crop_bottom) = (0, 0, 0, 0);
        if let Some(r) = v4l2::get_crop(&preview_node) {
            let sw = if status.source_w > 0 {
                status.source_w
            } else {
                1920
            };
            let sh = if status.source_h > 0 {
                status.source_h
            } else {
                1080
            };
            crop_left = r.left.max(0) as u32;
            crop_top = r.top.max(0) as u32;
            crop_right = sw.saturating_sub(crop_left.saturating_add(r.width));
            crop_bottom = sh.saturating_sub(crop_top.saturating_add(r.height));
        }

        let audio_sinks = list_audio_sinks();
        let default_audio_sink = get_default_audio_sink();
        let mic_sources = list_mic_sources();
        let selected_mic = mic_sources
            .first()
            .map(|(dev, _)| dev.clone())
            .unwrap_or_default();

        let flashback_dir = pick_flashback_dir();

        let mut app = Self {
            status,
            last_status_poll: Instant::now(),
            preview_node,
            record_node,
            flashback_node,
            preview_res: PreviewRes::Native,
            active_preview_dims: (0, 0),
            egui_ctx,
            shared: Arc::new(Mutex::new(SharedFrame {
                image: None,
                seq: 0,
                host_delay_ms: 0.0,
                active_node: None,
                error: None,
            })),
            capture_stop: Arc::new(AtomicBool::new(false)),
            capture_thread: None,
            texture: None,
            last_frame: None,
            last_tex_seq: 0,
            host_delay_ms: 0.0,
            preview_delay_ms: 0,
            preview_delay_queue: VecDeque::new(),
            vaapi_elem,
            has_nvenc,
            available_encoders,
            encoder: VideoEncoder::HardwareH264,
            bitrate_mbps: bitrate.clamp(0.5, 60.0),
            gop: gop.clamp(1, 255),
            audio_sync_ms: 0,
            separate_mic_track: false,
            mic_sources,
            selected_mic,
            brightness: brightness.clamp(-128, 127),
            contrast: contrast.clamp(0, 255),
            saturation: saturation.clamp(0, 255),
            hue: hue.clamp(-180, 180),
            aspect_mode: aspect_mode.clamp(0, 3),
            scale_filter: scale_filter.clamp(0, 1),
            deinterlace_mode: deinterlace_mode.clamp(0, 2),
            no_signal_pattern: no_signal_pattern.clamp(0, 2),
            hflip,
            vflip,
            crop_left,
            crop_right,
            crop_top,
            crop_bottom,
            rgb_range: rgb_range.clamp(0, 2),
            color_matrix: color_matrix.clamp(0, 2),
            input_csc: input_csc.clamp(0, 2),
            tx_video_enable,
            tx_audio_enable,
            tx_color_mode: tx_color_mode.clamp(0, 2),
            show_controls: true,
            show_stream_panel: false,
            rec_child: None,
            rec_started: None,
            rec_path: None,
            flashback_child: None,
            flashback_dir,
            flashback_duration: FlashbackDuration::Sec30,
            flashback_has_audio: false,
            flashback_saving: Arc::new(AtomicBool::new(false)),
            audio_child: None,
            audio_listening: false,
            audio_sinks,
            default_audio_sink,
            monitor_sink: String::new(),
            audio_meter: AudioMeter::start(),
            stream_child: None,
            stream_url: "rtmp://live.twitch.tv/app".into(),
            stream_key: String::new(),
            toast: format!("hd60-studio v{APP_VERSION} ready"),
            bg_toast: Arc::new(Mutex::new(None)),
            settings_dirty: None,
            driver_info,
            update_check: Arc::new(Mutex::new(updater::UpdateCheckState::default())),
            install_job: Arc::new(Mutex::new(updater::InstallJobState::default())),
            show_driver_modal: false,
        };

        updater::spawn_update_check(Arc::clone(&app.update_check), app.egui_ctx.clone());

        if app.load_settings() {
            if app.driver_info.loaded {
                app.apply_all_controls();
                app.apply_crop();
            }
            install_login_restore();
        }
        if app.driver_info.loaded {
            app.restart_preview();
        }
        app
    }

    fn stop_all_capture(&mut self) {
        self.stop_preview();
        self.stop_audio_monitor();
        if let Some(mut c) = self.rec_child.take() {
            Self::send_sigint(&mut c);
            self.rec_started = None;
        }
        if let Some(mut c) = self.flashback_child.take() {
            Self::send_sigint(&mut c);
            let _ = fs::remove_dir_all(&self.flashback_dir);
        }
        if let Some(mut c) = self.stream_child.take() {
            Self::send_sigint(&mut c);
        }
    }

    fn check_driver_updates(&self) {
        updater::spawn_update_check(Arc::clone(&self.update_check), self.egui_ctx.clone());
    }

    fn begin_driver_install(&mut self) {
        self.stop_all_capture();
        self.show_driver_modal = true;
        let rel = self
            .update_check
            .lock()
            .ok()
            .and_then(|s| s.release.clone());
        updater::spawn_driver_install(
            rel,
            self.driver_info.has_deb_installer,
            Arc::clone(&self.install_job),
            self.egui_ctx.clone(),
        );
    }

    fn mark_dirty(&mut self) {
        self.settings_dirty = Some(Instant::now());
    }

    fn load_settings(&mut self) -> bool {
        let path = config_path();
        let Ok(txt) = fs::read_to_string(&path) else {
            return false;
        };
        for raw_line in txt.lines() {
            let line = raw_line.trim();
            if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
                continue;
            }
            let Some((k, v)) = line.split_once('=') else {
                continue;
            };
            let k = k.trim();
            let v = v.trim();
            match k {
                "preview_res" => self.preview_res = PreviewRes::from_key(v),
                "encoder" => {
                    let enc = VideoEncoder::from_key(v);
                    if self.available_encoders.contains(&enc) {
                        self.encoder = enc;
                    }
                }
                "bitrate_mbps" => {
                    if let Ok(x) = v.parse::<f32>() {
                        self.bitrate_mbps = x.clamp(0.5, 60.0);
                    }
                }
                "gop" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.gop = x.clamp(1, 255);
                    }
                }
                "flashback_secs" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.flashback_duration = FlashbackDuration::from_secs(x);
                    }
                }
                "audio_sync_ms" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.audio_sync_ms = x.clamp(-500, 500);
                    }
                }
                "separate_mic_track" => self.separate_mic_track = v == "1" || v == "true",
                "selected_mic" => {
                    if !v.is_empty() && self.mic_sources.iter().any(|(d, _)| d == v) {
                        self.selected_mic = v.to_string();
                    }
                }
                "monitor_sink" => {
                    if v.is_empty()
                        || self.audio_sinks.is_empty()
                        || self.audio_sinks.iter().any(|(d, _)| d == v)
                    {
                        self.monitor_sink = v.to_string();
                    }
                }
                "preview_delay_ms" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.preview_delay_ms = x.min(300);
                    }
                }
                "stream_url" => {
                    if !v.is_empty() {
                        self.stream_url = v.to_string();
                    }
                }
                "show_controls" => self.show_controls = v == "1" || v == "true",
                "brightness" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.brightness = x.clamp(-128, 127);
                    }
                }
                "contrast" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.contrast = x.clamp(0, 255);
                    }
                }
                "saturation" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.saturation = x.clamp(0, 255);
                    }
                }
                "hue" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.hue = x.clamp(-180, 180);
                    }
                }
                "aspect_mode" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.aspect_mode = x.clamp(0, 3);
                    }
                }
                "scale_filter" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.scale_filter = x.clamp(0, 1);
                    }
                }
                "deinterlace_mode" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.deinterlace_mode = x.clamp(0, 2);
                    }
                }
                "no_signal_pattern" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.no_signal_pattern = x.clamp(0, 2);
                    }
                }
                "hflip" => self.hflip = v == "1" || v == "true",
                "vflip" => self.vflip = v == "1" || v == "true",
                "crop_left" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.crop_left = x.min(200);
                    }
                }
                "crop_right" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.crop_right = x.min(200);
                    }
                }
                "crop_top" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.crop_top = x.min(200);
                    }
                }
                "crop_bottom" => {
                    if let Ok(x) = v.parse::<u32>() {
                        self.crop_bottom = x.min(200);
                    }
                }
                "rgb_range" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.rgb_range = x.clamp(0, 2);
                    }
                }
                "color_matrix" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.color_matrix = x.clamp(0, 2);
                    }
                }
                "input_csc" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.input_csc = x.clamp(0, 2);
                    }
                }
                "tx_video_enable" => self.tx_video_enable = v == "1" || v == "true",
                "tx_audio_enable" => self.tx_audio_enable = v == "1" || v == "true",
                "tx_color_mode" => {
                    if let Ok(x) = v.parse::<i32>() {
                        self.tx_color_mode = x.clamp(0, 2);
                    }
                }
                _ => {}
            }
        }
        true
    }

    fn save_settings(&self) {
        let path = config_path();
        if let Some(parent) = path.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let body = format!(
            "# Elgato HD60 Pro Studio v{APP_VERSION} settings\n\
             preview_res={}\n\
             encoder={}\n\
             bitrate_mbps={:.2}\n\
             gop={}\n\
             flashback_secs={}\n\
             audio_sync_ms={}\n\
             separate_mic_track={}\n\
             selected_mic={}\n\
             monitor_sink={}\n\
             preview_delay_ms={}\n\
             stream_url={}\n\
             show_controls={}\n\
             brightness={}\n\
             contrast={}\n\
             saturation={}\n\
             hue={}\n\
             aspect_mode={}\n\
             scale_filter={}\n\
             deinterlace_mode={}\n\
             no_signal_pattern={}\n\
             hflip={}\n\
             vflip={}\n\
             crop_left={}\n\
             crop_right={}\n\
             crop_top={}\n\
             crop_bottom={}\n\
             rgb_range={}\n\
             color_matrix={}\n\
             input_csc={}\n\
             tx_video_enable={}\n\
             tx_audio_enable={}\n\
             tx_color_mode={}\n",
            self.preview_res.key(),
            self.encoder.key(),
            self.bitrate_mbps,
            self.gop,
            self.flashback_duration.secs(),
            self.audio_sync_ms,
            u8::from(self.separate_mic_track),
            self.selected_mic,
            self.monitor_sink,
            self.preview_delay_ms,
            self.stream_url.trim(),
            u8::from(self.show_controls),
            self.brightness,
            self.contrast,
            self.saturation,
            self.hue,
            self.aspect_mode,
            self.scale_filter,
            self.deinterlace_mode,
            self.no_signal_pattern,
            u8::from(self.hflip),
            u8::from(self.vflip),
            self.crop_left,
            self.crop_right,
            self.crop_top,
            self.crop_bottom,
            self.rgb_range,
            self.color_matrix,
            self.input_csc,
            u8::from(self.tx_video_enable),
            u8::from(self.tx_audio_enable),
            self.tx_color_mode,
        );
        let _ = fs::write(path, body);
        install_login_restore();
    }

    fn stop_preview(&mut self) {
        self.capture_stop.store(true, Ordering::Relaxed);
        if let Some(h) = self.capture_thread.take() {
            let _ = h.join();
        }
        self.preview_delay_queue.clear();
    }

    fn restart_preview(&mut self) {
        self.stop_preview();
        let (w, h) = self
            .preview_res
            .dims(self.status.source_w, self.status.source_h);
        self.active_preview_dims = (w, h);
        // Prefer currently idle HD60 Pro nodes so preview coexists seamlessly with OBS / Discord
        let fresh_status = v4l2::read_card_status();
        let mut candidates = v4l2::ordered_idle_nodes(&fresh_status);
        if !candidates.iter().any(|n| n == &self.preview_node) {
            candidates.push(self.preview_node.clone());
        }
        let shared = Arc::clone(&self.shared);
        let ctx = self.egui_ctx.clone();
        let stop = Arc::new(AtomicBool::new(false));
        self.capture_stop = Arc::clone(&stop);

        self.capture_thread = Some(thread::spawn(move || {
            let (mut cap, chosen_dev) = match v4l2::V4l2Capture::open_first_available(&candidates, w, h) {
                Ok(pair) => pair,
                Err(e) => {
                    if let Ok(mut s) = shared.lock() {
                        s.error = Some(e);
                    }
                    ctx.request_repaint();
                    return;
                }
            };
            if let Ok(mut s) = shared.lock() {
                s.active_node = Some(chosen_dev);
                s.error = None;
            }
            let cap_w = cap.width as usize;
            let cap_h = cap.height as usize;
            let mut pool: Vec<Arc<egui::ColorImage>> = Vec::with_capacity(4);

            while !stop.load(Ordering::Relaxed) {
                // Free excess idle buffers (e.g. after reducing/disabling Preview Sync delay)
                let mut idle_kept = 0usize;
                pool.retain(|a| {
                    if a.size != [cap_w, cap_h] {
                        return false;
                    }
                    if Arc::strong_count(a) == 1 {
                        idle_kept += 1;
                        idle_kept <= 3
                    } else {
                        true
                    }
                });

                // Reuse an exclusively-owned ColorImage buffer (zero allocations, zero copies)
                let idx = if let Some(i) = pool.iter().position(|a| Arc::strong_count(a) == 1) {
                    i
                } else {
                    pool.push(Arc::new(egui::ColorImage::filled(
                        [cap_w, cap_h],
                        egui::Color32::BLACK,
                    )));
                    pool.len() - 1
                };

                let grab_res = {
                    let img = Arc::get_mut(&mut pool[idx]).expect("exclusive pool slot");
                    cap.grab_latest_rgba(img.as_raw_mut(), 100)
                };

                match grab_res {
                    Ok(Some(delay_ms)) => {
                        if let Ok(mut s) = shared.lock() {
                            s.image = Some(Arc::clone(&pool[idx]));
                            s.seq += 1;
                            s.host_delay_ms = delay_ms;
                            s.error = None;
                        }
                        // Wake UI immediately the microsecond a fresh frame lands
                        ctx.request_repaint();
                    }
                    Ok(None) => {}
                    Err(e) => {
                        if let Ok(mut s) = shared.lock() {
                            s.error = Some(e);
                        }
                        ctx.request_repaint();
                        thread::sleep(Duration::from_millis(200));
                    }
                }
            }
        }));
    }

    fn apply_procamp(&self) {
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_BRIGHTNESS, self.brightness);
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_CONTRAST, self.contrast);
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_SATURATION, self.saturation);
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_HUE, self.hue);
    }

    fn apply_encoder_ctrls(&self) {
        let bps = (self.bitrate_mbps * 1_000_000.0).round() as i32;
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::V4L2_CID_MPEG_VIDEO_BITRATE,
            bps.clamp(262_144, 60_000_000),
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::V4L2_CID_MPEG_VIDEO_GOP_SIZE,
            self.gop.clamp(1, 255),
        );
    }

    fn apply_all_controls(&self) {
        self.apply_procamp();
        self.apply_encoder_ctrls();
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_HFLIP, i32::from(self.hflip));
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::V4L2_CID_VFLIP, i32::from(self.vflip));
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::V4L2_CID_DV_RX_RGB_RANGE,
            self.rgb_range,
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_COLOR_MATRIX,
            self.color_matrix,
        );
        let _ = v4l2::set_ctrl(&self.preview_node, v4l2::MZ0380_CID_INPUT_CSC, self.input_csc);
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_SCALE_FILTER,
            self.scale_filter,
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_ASPECT_MODE,
            self.aspect_mode,
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_DEINTERLACE,
            self.deinterlace_mode,
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_NO_SIGNAL_PATTERN,
            self.no_signal_pattern,
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_TX_VIDEO_ENABLE,
            i32::from(self.tx_video_enable),
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_TX_AUDIO_ENABLE,
            i32::from(self.tx_audio_enable),
        );
        let _ = v4l2::set_ctrl(
            &self.preview_node,
            v4l2::MZ0380_CID_TX_COLOR_MODE,
            self.tx_color_mode,
        );
    }

    fn apply_crop(&self) {
        let sw = if self.status.source_w > 0 {
            self.status.source_w
        } else {
            1920
        };
        let sh = if self.status.source_h > 0 {
            self.status.source_h
        } else {
            1080
        };
        let left = (self.crop_left & !1).min(sw.saturating_sub(64));
        let top = (self.crop_top & !1).min(sh.saturating_sub(64));
        let width = sw
            .saturating_sub(left)
            .saturating_sub(self.crop_right & !1)
            .max(64)
            & !1;
        let height = sh
            .saturating_sub(top)
            .saturating_sub(self.crop_bottom & !1)
            .max(64)
            & !1;
        let rect = v4l2::CropRect {
            left: left as i32,
            top: top as i32,
            width,
            height,
        };

        let mut targets: Vec<&str> = Vec::new();
        for n in &self.status.nodes {
            if !targets.contains(&n.as_str()) {
                targets.push(n.as_str());
            }
        }
        for n in [
            self.preview_node.as_str(),
            self.record_node.as_str(),
            self.flashback_node.as_str(),
        ] {
            if !targets.contains(&n) {
                targets.push(n);
            }
        }
        for dev in targets {
            if !v4l2::is_substream_node(dev) {
                let _ = v4l2::set_crop(dev, rect);
            }
        }
    }

    fn apply_preset(&mut self, preset: ConsolePreset) {
        match preset {
            ConsolePreset::Auto => {
                self.aspect_mode = 1; // Keep Aspect
                self.scale_filter = 1; // Bilinear
                self.deinterlace_mode = 0; // Card Hardware
                self.hflip = false;
                self.vflip = false;
                self.crop_left = 0;
                self.crop_right = 0;
                self.crop_top = 0;
                self.crop_bottom = 0;
                self.rgb_range = 0; // Auto
                self.color_matrix = 0; // Auto
                self.input_csc = 0; // Auto
            }
            ConsolePreset::WiiGameCube => {
                self.aspect_mode = 2; // Force 4:3
                self.scale_filter = 1; // Bilinear
                self.deinterlace_mode = 2; // Host Linear Blend
                self.crop_left = 16;
                self.crop_right = 16;
                self.crop_top = 8;
                self.crop_bottom = 8;
                self.rgb_range = 1; // Limited
                self.color_matrix = 1; // BT.601
                self.input_csc = 0; // Auto
            }
            ConsolePreset::SwitchPs4 => {
                self.aspect_mode = 3; // Force 16:9
                self.scale_filter = 1; // Bilinear
                self.deinterlace_mode = 0; // Card Hardware
                self.crop_left = 0;
                self.crop_right = 0;
                self.crop_top = 0;
                self.crop_bottom = 0;
                self.rgb_range = 1; // Limited
                self.color_matrix = 2; // BT.709
                self.input_csc = 0; // Auto
            }
            ConsolePreset::RetroUpscaler => {
                self.aspect_mode = 1; // Keep Aspect
                self.scale_filter = 0; // Nearest (Pixel-Sharp)
                self.deinterlace_mode = 1; // Raw Interlaced / progressive passthrough
                self.crop_left = 0;
                self.crop_right = 0;
                self.crop_top = 0;
                self.crop_bottom = 0;
                self.rgb_range = 2; // Full
                self.color_matrix = 1; // BT.601
                self.input_csc = 0; // Auto
            }
            ConsolePreset::PcCapture => {
                self.aspect_mode = 1; // Keep Aspect
                self.scale_filter = 1; // Bilinear
                self.deinterlace_mode = 0; // Card Hardware
                self.crop_left = 0;
                self.crop_right = 0;
                self.crop_top = 0;
                self.crop_bottom = 0;
                self.rgb_range = 2; // Full
                self.color_matrix = 2; // BT.709
                self.input_csc = 1; // Force RGB->YUV
            }
        }
        self.apply_all_controls();
        self.apply_crop();
        self.mark_dirty();
        self.toast = format!("Applied preset: {}", preset.label());
    }

    fn push_queue_with_delay(args: &mut Vec<String>, delay_ms: u32) {
        args.push("queue".into());
        if delay_ms > 0 {
            let ns = delay_ms as u64 * 1_000_000;
            let max_ns = (ns + 2_000_000_000).max(3_000_000_000);
            args.push(format!("min-threshold-time={ns}"));
            args.push("max-size-buffers=0".into());
            args.push("max-size-bytes=0".into());
            args.push(format!("max-size-time={max_ns}"));
        }
    }

    fn push_video_branch(
        &self,
        args: &mut Vec<String>,
        device: &str,
        w: u32,
        h: u32,
        target_pad: &str,
        key_int_max: Option<u32>,
        ultrafast_x264: bool,
    ) {
        let kbps = (self.bitrate_mbps * 1000.0).round() as u32;
        let video_delay_ms = if self.audio_sync_ms < 0 {
            (-self.audio_sync_ms) as u32
        } else {
            0
        };

        args.push("v4l2src".into());
        args.push(format!("device={device}"));
        args.push("!".into());

        match self.encoder {
            VideoEncoder::HardwareH264 => {
                args.push("video/x-h264".into());
                args.push("!".into());
                args.push("h264parse".into());
                args.push("config-interval=-1".into());
                args.push("!".into());
                Self::push_queue_with_delay(args, video_delay_ms);
                args.push("!".into());
                args.push(target_pad.into());
            }
            VideoEncoder::GpuVaapi => {
                let elem = self.vaapi_elem.unwrap_or("vah264enc");
                args.push(format!("video/x-raw,format=I420,width={w},height={h}"));
                args.push("!".into());
                Self::push_queue_with_delay(args, video_delay_ms);
                args.push("!".into());
                args.push("videoconvert".into());
                args.push("!".into());
                args.push(elem.into());
                args.push(format!("bitrate={kbps}"));
                args.push("!".into());
                args.push("h264parse".into());
                args.push("config-interval=-1".into());
                args.push("!".into());
                args.push(target_pad.into());
            }
            VideoEncoder::GpuNvenc => {
                args.push(format!("video/x-raw,format=I420,width={w},height={h}"));
                args.push("!".into());
                Self::push_queue_with_delay(args, video_delay_ms);
                args.push("!".into());
                args.push("videoconvert".into());
                args.push("!".into());
                args.push(if self.has_nvenc {
                    "nvh264enc".into()
                } else {
                    "x264enc".into()
                });
                args.push(format!("bitrate={kbps}"));
                args.push("!".into());
                args.push("h264parse".into());
                args.push("config-interval=-1".into());
                args.push("!".into());
                args.push(target_pad.into());
            }
            VideoEncoder::SoftwareX264 => {
                args.push(format!("video/x-raw,format=I420,width={w},height={h}"));
                args.push("!".into());
                Self::push_queue_with_delay(args, video_delay_ms);
                args.push("!".into());
                args.push("x264enc".into());
                args.push("tune=zerolatency".into());
                args.push(format!(
                    "speed-preset={}",
                    if ultrafast_x264 {
                        "ultrafast"
                    } else {
                        "veryfast"
                    }
                ));
                args.push(format!("bitrate={kbps}"));
                if let Some(k) = key_int_max {
                    args.push(format!("key-int-max={k}"));
                }
                args.push("!".into());
                args.push("h264parse".into());
                args.push("config-interval=-1".into());
                args.push("!".into());
                args.push(target_pad.into());
            }
        }
    }

    fn push_audio_branch(
        args: &mut Vec<String>,
        device: &str,
        aac_bps: u32,
        audio_delay_ms: u32,
        force_stereo: bool,
        target_pad: &str,
    ) {
        args.push("pulsesrc".into());
        args.push(format!("device={device}"));
        args.push("!".into());
        if force_stereo {
            args.push("audio/x-raw,rate=48000,channels=2".into());
        } else {
            args.push("audio/x-raw,rate=48000".into());
        }
        args.push("!".into());
        Self::push_queue_with_delay(args, audio_delay_ms);
        args.push("!".into());
        args.push("audioconvert".into());
        args.push("!".into());
        args.push("audioresample".into());
        args.push("!".into());
        args.push("avenc_aac".into());
        args.push(format!("bitrate={aac_bps}"));
        args.push("!".into());
        args.push("aacparse".into());
        args.push("!".into());
        args.push(target_pad.into());
    }

    fn monitor_sink_label(&self) -> String {
        if self.monitor_sink.is_empty() {
            return "System Default".into();
        }
        self.audio_sinks
            .iter()
            .find(|(name, _)| name == &self.monitor_sink)
            .map(|(_, desc)| desc.clone())
            .unwrap_or_else(|| friendly_sink_fallback(&self.monitor_sink))
    }

    fn effective_monitor_sink(&self) -> &str {
        if self.monitor_sink.is_empty() {
            &self.default_audio_sink
        } else {
            &self.monitor_sink
        }
    }

    fn is_bluetooth_sink(&self) -> bool {
        self.effective_monitor_sink()
            .to_ascii_lowercase()
            .contains("bluez")
    }

    fn set_preview_delay_ms(&mut self, ms: u32) {
        let clamped = ms.min(300);
        if self.preview_delay_ms == clamped {
            return;
        }
        self.preview_delay_ms = clamped;
        if clamped == 0 {
            self.preview_delay_queue.clear();
            self.toast = "Preview Sync: 0 ms (instant)".into();
        } else {
            self.toast = format!("Preview Sync: {clamped} ms (local preview delay)");
        }
        self.mark_dirty();
    }

    fn refresh_audio_sinks(&mut self) {
        self.audio_sinks = list_audio_sinks();
        self.default_audio_sink = get_default_audio_sink();
        if !self.monitor_sink.is_empty()
            && !self.audio_sinks.is_empty()
            && !self.audio_sinks.iter().any(|(d, _)| d == &self.monitor_sink)
        {
            self.monitor_sink.clear();
            self.mark_dirty();
        }
        self.toast = format!("Found {} audio output device(s)", self.audio_sinks.len());
    }

    fn stop_audio_monitor(&mut self) {
        if let Some(mut c) = self.audio_child.take() {
            let _ = c.kill();
            let _ = c.wait();
        }
        self.audio_listening = false;
    }

    fn start_audio_monitor(&mut self) {
        self.stop_audio_monitor();
        let Some(src) = find_audio_source() else {
            self.toast = "HD60 Pro audio source not found in PipeWire".into();
            return;
        };

        // Use independent PipeWire/PulseAudio capture & playback streams via GStreamer so
        // the capture card's 10 ms PCIe DMA bursts never force the playback sink into a
        // cross-clock follower graph (which caused XRUN crackles under pw-loopback).
        let mut gst_args: Vec<String> = vec![
            "-q".into(),
            "pulsesrc".into(),
            format!("device={src}"),
            "provide-clock=false".into(),
            "latency-time=20000".into(),
            "buffer-time=60000".into(),
            "!".into(),
            "audio/x-raw,format=S16LE,rate=48000,channels=2".into(),
            "!".into(),
            "queue".into(),
            "max-size-buffers=0".into(),
            "max-size-bytes=0".into(),
            "max-size-time=60000000".into(),
            "leaky=downstream".into(),
            "!".into(),
            "pulsesink".into(),
            "client-name=HD60 Pro Monitor".into(),
            "latency-time=20000".into(),
            "buffer-time=60000".into(),
            "sync=false".into(),
        ];
        if !self.monitor_sink.is_empty() {
            gst_args.push(format!("device={}", self.monitor_sink));
        }

        let spawn_res = Command::new("gst-launch-1.0")
            .args(&gst_args)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .or_else(|_| {
                // Fallback to pw-loopback with 21.3 ms quantum (>2x card's 10 ms DMA cadence)
                let mut pw_args: Vec<String> = vec!["-C".into(), src, "--latency=25".into()];
                if !self.monitor_sink.is_empty() {
                    pw_args.push("-P".into());
                    pw_args.push(self.monitor_sink.clone());
                }
                pw_args.push(
                    "--capture-props=node.latency=1024/48000 node.description=\"HD60 Pro Audio\""
                        .into(),
                );
                pw_args.push(
                    "--playback-props=media.class=Stream/Output/Audio node.latency=1024/48000 node.description=\"HD60 Pro Monitor\""
                        .into(),
                );
                Command::new("pw-loopback")
                    .args(&pw_args)
                    .stdin(Stdio::null())
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .spawn()
            });

        match spawn_res {
            Ok(child) => {
                self.audio_child = Some(child);
                self.audio_listening = true;
                self.toast = format!("Audio Monitor ON -> {}", self.monitor_sink_label());
            }
            Err(e) => {
                self.audio_listening = false;
                self.toast = format!("Audio monitor failed: {e}");
            }
        }
    }

    fn toggle_audio(&mut self) {
        if self.audio_listening || self.audio_child.is_some() {
            self.stop_audio_monitor();
            self.toast = "Audio Monitor OFF".into();
        } else {
            self.start_audio_monitor();
        }
    }

    fn select_monitor_sink(&mut self, new_sink: String) {
        if self.monitor_sink == new_sink {
            return;
        }
        if new_sink.is_empty() {
            self.default_audio_sink = get_default_audio_sink();
        }
        self.monitor_sink = new_sink;
        self.mark_dirty();
        if self.audio_listening {
            self.start_audio_monitor();
        } else {
            self.toast = format!("Audio Output set to {}", self.monitor_sink_label());
        }
    }

    fn take_screenshot(&mut self) {
        let img = self.last_frame.clone().or_else(|| {
            self.shared
                .lock()
                .ok()
                .and_then(|s| s.image.clone())
        });
        let Some(img) = img else {
            self.toast = "No frame available yet".into();
            return;
        };
        let w = img.width() as u32;
        let h = img.height() as u32;
        if w == 0 || h == 0 {
            self.toast = "No frame available yet".into();
            return;
        }
        let home = std::env::var("HOME").unwrap_or_else(|_| "/tmp".into());
        let dir = PathBuf::from(&home).join("Pictures");
        let _ = fs::create_dir_all(&dir);
        let ts = Local::now().format("%Y%m%d-%H%M%S");
        let path = dir.join(format!("HD60Pro-{ts}.png"));

        match File::create(&path) {
            Ok(file) => {
                let mut enc = png::Encoder::new(BufWriter::new(file), w, h);
                enc.set_color(png::ColorType::Rgba);
                enc.set_depth(png::BitDepth::Eight);
                if let Ok(mut writer) = enc.write_header() {
                    if writer.write_image_data(img.as_raw()).is_ok() {
                        self.toast = format!("Saved screenshot: {}", path.display());
                        return;
                    }
                }
                self.toast = "Failed to write PNG".into();
            }
            Err(e) => self.toast = format!("Screenshot error: {e}"),
        }
    }

    fn send_sigint(child: &mut Child) {
        unsafe {
            libc::kill(child.id() as libc::pid_t, libc::SIGINT);
        }
        let deadline = Instant::now() + Duration::from_secs(3);
        while Instant::now() < deadline {
            if let Ok(Some(_)) = child.try_wait() {
                return;
            }
            thread::sleep(Duration::from_millis(50));
        }
        let _ = child.kill();
        let _ = child.wait();
    }

    fn toggle_record(&mut self) {
        if let Some(mut child) = self.rec_child.take() {
            Self::send_sigint(&mut child);
            self.rec_started = None;
            if let Some(p) = self.rec_path.take() {
                self.toast = format!("Saved recording: {}", p.display());
            }
            return;
        }

        self.apply_encoder_ctrls();
        self.apply_crop();

        let home = std::env::var("HOME").unwrap_or_else(|_| "/tmp".into());
        let dir = PathBuf::from(&home).join("Videos");
        let _ = fs::create_dir_all(&dir);
        let ts = Local::now().format("%Y%m%d-%H%M%S");
        let use_mkv_dual = self.separate_mic_track && !self.selected_mic.is_empty();
        let ext = if use_mkv_dual { "mkv" } else { "mp4" };
        let path = dir.join(format!("HD60Pro-{ts}.{ext}"));

        let audio_src = find_audio_source();
        let audio_delay_ms = self.audio_sync_ms.max(0) as u32;
        let (w, h) = self
            .preview_res
            .dims(self.status.source_w, self.status.source_h);

        let mut avoid = vec![self.preview_node.as_str()];
        if self.flashback_child.is_some() {
            avoid.push(self.flashback_node.as_str());
        }
        self.record_node = v4l2::pick_idle_node_avoiding(&avoid);

        let mut args = vec!["-e".to_string()];
        self.push_video_branch(&mut args, &self.record_node, w, h, "mux.", None, false);

        if let Some(asrc) = audio_src {
            Self::push_audio_branch(&mut args, &asrc, 192_000, audio_delay_ms, true, "mux.");
        }
        if use_mkv_dual {
            Self::push_audio_branch(&mut args, &self.selected_mic, 160_000, 0, false, "mux.");
        }

        if use_mkv_dual {
            args.extend([
                "matroskamux".into(),
                "name=mux".into(),
                "!".into(),
                "filesink".into(),
                format!("location={}", path.display()),
            ]);
        } else {
            args.extend([
                "mp4mux".into(),
                "name=mux".into(),
                "faststart=true".into(),
                "!".into(),
                "filesink".into(),
                format!("location={}", path.display()),
            ]);
        }

        match Command::new("gst-launch-1.0")
            .args(&args)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            Ok(child) => {
                self.rec_child = Some(child);
                self.rec_started = Some(Instant::now());
                self.rec_path = Some(path.clone());
                self.toast = format!(
                    "Recording ({}) to {}",
                    self.encoder.label(),
                    path.display()
                );
            }
            Err(e) => self.toast = format!("Record failed: {e}"),
        }
    }

    fn toggle_flashback(&mut self) {
        if let Some(mut child) = self.flashback_child.take() {
            Self::send_sigint(&mut child);
            let _ = fs::remove_dir_all(&self.flashback_dir);
            self.toast = "Flashback RAM buffer OFF".into();
            return;
        }

        self.apply_encoder_ctrls();
        self.apply_crop();

        self.flashback_dir = pick_flashback_dir();
        let _ = fs::remove_dir_all(&self.flashback_dir);
        let _ = fs::create_dir_all(&self.flashback_dir);

        let (w, h) = self
            .preview_res
            .dims(self.status.source_w, self.status.source_h);
        let loc = self.flashback_dir.join("seg-%04d.mkv");
        let audio_src = find_audio_source();
        let audio_delay_ms = self.audio_sync_ms.max(0) as u32;
        self.flashback_has_audio = audio_src.is_some();

        let mut avoid = vec![self.preview_node.as_str()];
        if self.rec_child.is_some() || self.stream_child.is_some() {
            avoid.push(self.record_node.as_str());
        }
        self.flashback_node = v4l2::pick_idle_node_avoiding(&avoid);

        let mut args = vec!["-e".to_string()];
        self.push_video_branch(
            &mut args,
            &self.flashback_node,
            w,
            h,
            "mux.video",
            Some(60),
            true,
        );
        if let Some(asrc) = audio_src {
            Self::push_audio_branch(
                &mut args,
                &asrc,
                192_000,
                audio_delay_ms,
                true,
                "mux.audio_0",
            );
        }
        args.extend([
            "splitmuxsink".into(),
            "name=mux".into(),
            "muxer=matroskamux".into(),
            "max-size-time=5000000000".into(),
            format!("max-files={}", self.flashback_duration.max_files()),
            format!("location={}", loc.display()),
        ]);

        match Command::new("gst-launch-1.0")
            .args(&args)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            Ok(child) => {
                self.flashback_child = Some(child);
                let storage = if self.flashback_dir.starts_with("/dev/shm") {
                    "RAM"
                } else {
                    "tmp"
                };
                self.toast = format!(
                    "Flashback {} {} buffer ON ({}) — F9 to save",
                    self.flashback_duration.label(),
                    storage,
                    self.encoder.label()
                );
            }
            Err(e) => self.toast = format!("Flashback failed: {e}"),
        }
    }

    fn save_flashback_clip(&mut self) {
        if self.flashback_saving.load(Ordering::Relaxed) {
            self.toast = "Already merging a Flashback clip...".into();
            return;
        }
        let mut segs: Vec<(std::time::SystemTime, PathBuf)> = fs::read_dir(&self.flashback_dir)
            .into_iter()
            .flatten()
            .flatten()
            .filter_map(|e| {
                let p = e.path();
                if p.extension().and_then(|s| s.to_str()) == Some("mkv") {
                    let meta = e.metadata().ok()?;
                    if meta.len() == 0 {
                        return None;
                    }
                    let mt = meta.modified().ok()?;
                    Some((mt, p))
                } else {
                    None
                }
            })
            .collect();
        segs.sort_by_key(|(mt, _)| *mt);

        // Skip the newest still-open segment when completed segments exist
        if segs.len() > 1 {
            segs.pop();
        }
        if segs.is_empty() {
            self.toast = "Flashback buffer empty (wait ~5s)".into();
            return;
        }

        let home = std::env::var("HOME").unwrap_or_else(|_| "/tmp".into());
        let out_dir = PathBuf::from(&home).join("Videos");
        let _ = fs::create_dir_all(&out_dir);
        let ts = Local::now().format("%Y%m%d-%H%M%S").to_string();
        let out_path = out_dir.join(format!("HD60Pro-Flashback-{ts}.mkv"));
        let stage_dir = self.flashback_dir.join(format!("merge-{ts}"));
        let has_audio = self.flashback_has_audio;
        let seg_paths: Vec<PathBuf> = segs.into_iter().map(|(_, p)| p).collect();

        let saving_flag = Arc::clone(&self.flashback_saving);
        let bg_toast = Arc::clone(&self.bg_toast);
        saving_flag.store(true, Ordering::Relaxed);
        self.toast = format!("Merging {} Flashback segments in background...", seg_paths.len());

        thread::spawn(move || {
            let msg = merge_flashback_segments(&seg_paths, &stage_dir, &out_path, has_audio);
            let _ = fs::remove_dir_all(&stage_dir);
            if let Ok(mut slot) = bg_toast.lock() {
                *slot = Some(msg);
            }
            saving_flag.store(false, Ordering::Relaxed);
        });
    }

    fn toggle_stream(&mut self) {
        if let Some(mut child) = self.stream_child.take() {
            Self::send_sigint(&mut child);
            self.toast = "RTMP stream stopped".into();
            return;
        }
        if self.stream_url.trim().is_empty() || self.stream_key.trim().is_empty() {
            self.toast = "Enter RTMP URL and Stream Key first".into();
            return;
        }
        self.apply_encoder_ctrls();
        self.apply_crop();

        let full_rtmp = format!(
            "{}/{}",
            self.stream_url.trim_end_matches('/'),
            self.stream_key.trim()
        );
        let (w, h) = self
            .preview_res
            .dims(self.status.source_w, self.status.source_h);
        let audio_src = find_audio_source();
        let audio_delay_ms = self.audio_sync_ms.max(0) as u32;

        let mut avoid = vec![self.preview_node.as_str()];
        if self.flashback_child.is_some() {
            avoid.push(self.flashback_node.as_str());
        }
        self.record_node = v4l2::pick_idle_node_avoiding(&avoid);

        let mut args = vec!["-e".to_string()];
        self.push_video_branch(&mut args, &self.record_node, w, h, "mux.", Some(120), false);
        if let Some(asrc) = audio_src {
            Self::push_audio_branch(&mut args, &asrc, 160_000, audio_delay_ms, true, "mux.");
        }
        args.extend([
            "flvmux".into(),
            "name=mux".into(),
            "streamable=true".into(),
            "!".into(),
            "rtmpsink".into(),
            format!("location={full_rtmp}"),
        ]);

        match Command::new("gst-launch-1.0")
            .args(&args)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            Ok(child) => {
                self.stream_child = Some(child);
                self.toast = format!("Streaming LIVE over RTMP ({})", self.encoder.label());
            }
            Err(e) => self.toast = format!("Stream failed: {e}"),
        }
    }
}

fn merge_flashback_segments(
    seg_paths: &[PathBuf],
    stage_dir: &Path,
    out_path: &Path,
    has_audio: bool,
) -> String {
    if fs::create_dir_all(stage_dir).is_err() {
        return "Flashback merge error: failed to create staging directory".into();
    }

    // Snapshot completed segments before splitmuxsink rotates them
    let mut staged = Vec::new();
    for (idx, src) in seg_paths.iter().enumerate() {
        let dst = stage_dir.join(format!("part-{idx:03}.mkv"));
        if fs::copy(src, &dst).is_ok() {
            staged.push(dst);
        }
    }
    if staged.is_empty() {
        return "Flashback save failed: no readable segments".into();
    }
    if staged.len() == 1 {
        return match fs::copy(&staged[0], out_path) {
            Ok(_) => format!("Saved Flashback clip: {}", out_path.display()),
            Err(e) => format!("Save clip error: {e}"),
        };
    }

    // Primary path: lossless single-file remux via ffmpeg concat demuxer
    let list_path = stage_dir.join("list.txt");
    let mut list_content = String::new();
    for p in &staged {
        if let Some(name) = p.file_name().and_then(|n| n.to_str()) {
            list_content.push_str(&format!("file '{name}'\n"));
        }
    }
    if fs::write(&list_path, &list_content).is_ok() {
        let ffmpeg_ok = Command::new("ffmpeg")
            .current_dir(stage_dir)
            .args([
                "-y",
                "-f",
                "concat",
                "-safe",
                "0",
                "-i",
                "list.txt",
                "-c",
                "copy",
            ])
            .arg(out_path)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
        if ffmpeg_ok {
            return format!("Saved Flashback clip: {}", out_path.display());
        }
    }

    // Fallback path: lossless GStreamer concat pipeline
    let mut gargs = vec![
        "-e".to_string(),
        "concat".into(),
        "name=vc".into(),
        "!".into(),
        "h264parse".into(),
        "!".into(),
        "mux.".into(),
    ];
    if has_audio {
        gargs.extend([
            "concat".into(),
            "name=ac".into(),
            "!".into(),
            "aacparse".into(),
            "!".into(),
            "mux.".into(),
        ]);
    }
    gargs.extend([
        "matroskamux".into(),
        "name=mux".into(),
        "!".into(),
        "filesink".into(),
        format!("location={}", out_path.display()),
    ]);
    for (idx, p) in staged.iter().enumerate() {
        let d = format!("d{idx}");
        gargs.extend([
            "filesrc".into(),
            format!("location={}", p.display()),
            "!".into(),
            "matroskademux".into(),
            format!("name={d}"),
            format!("{d}.video_0"),
            "!".into(),
            "queue".into(),
            "!".into(),
            "vc.".into(),
        ]);
        if has_audio {
            gargs.extend([
                format!("{d}.audio_0"),
                "!".into(),
                "queue".into(),
                "!".into(),
                "ac.".into(),
            ]);
        }
    }
    let gst_ok = Command::new("gst-launch-1.0")
        .args(&gargs)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .map(|s| s.success())
        .unwrap_or(false);
    if gst_ok {
        return format!("Saved Flashback clip (gst): {}", out_path.display());
    }

    // Last-resort fallback: preserve parts in a dated folder so clip is never lost
    let fallback_dir = out_path.with_extension("");
    let _ = fs::create_dir_all(&fallback_dir);
    let mut saved = 0usize;
    for (idx, p) in staged.iter().enumerate() {
        let dst = fallback_dir.join(format!("part-{:02}.mkv", idx + 1));
        if fs::copy(p, dst).is_ok() {
            saved += 1;
        }
    }
    format!(
        "Saved {saved} Flashback parts to {} (install ffmpeg for single-file merge)",
        fallback_dir.display()
    )
}

impl Drop for Hd60StudioApp {
    fn drop(&mut self) {
        if self.settings_dirty.is_some() {
            self.save_settings();
        }
        self.stop_preview();
        if let Some(mut c) = self.rec_child.take() {
            Self::send_sigint(&mut c);
        }
        if let Some(mut c) = self.flashback_child.take() {
            Self::send_sigint(&mut c);
            let _ = fs::remove_dir_all(&self.flashback_dir);
        }
        if let Some(mut c) = self.stream_child.take() {
            Self::send_sigint(&mut c);
        }
        if let Some(mut c) = self.audio_child.take() {
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

impl eframe::App for Hd60StudioApp {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
        // Idle/VU fallback only — live video repaints are triggered immediately by the V4L2 capture thread
        ctx.request_repaint_after(Duration::from_millis(50));

        // Poll background Flashback merge completion
        if let Ok(mut slot) = self.bg_toast.lock() {
            if let Some(msg) = slot.take() {
                self.toast = msg;
            }
        }

        // Flush debounced settings auto-save
        if let Some(t) = self.settings_dirty {
            if t.elapsed() >= Duration::from_millis(400) {
                self.save_settings();
                self.settings_dirty = None;
            }
        }

        // Global F9 hotkey for Flashback clip save
        if ctx.input(|i| i.key_pressed(egui::Key::F9)) {
            if self.flashback_child.is_some() {
                self.save_flashback_clip();
            } else {
                self.toast = "Enable Flashback first to save clips with F9".into();
            }
        }

        // Periodic /proc/mz0380-state status refresh + child health check
        if self.last_status_poll.elapsed() >= Duration::from_secs(1) {
            let was_loaded = self.driver_info.loaded;
            self.driver_info = updater::detect_installed_driver();
            self.status = v4l2::read_card_status();
            self.last_status_poll = Instant::now();
            if !was_loaded && self.driver_info.loaded {
                let (p, r, f) = v4l2::pick_free_nodes(&self.status);
                self.preview_node = p;
                self.record_node = r;
                self.flashback_node = f;
                self.apply_all_controls();
                self.apply_crop();
                self.restart_preview();
            }
            if let Some(child) = &mut self.audio_child {
                if let Ok(Some(_)) = child.try_wait() {
                    self.audio_child = None;
                    self.audio_listening = false;
                }
            }
            if self.driver_info.loaded
                && self.preview_res == PreviewRes::Native
                && self.status.source_w > 0
                && self.status.source_h > 0
                && (self.status.source_w, self.status.source_h) != self.active_preview_dims
            {
                self.restart_preview();
            }
        }

        // Handle completed driver install / update
        let mut restart_after_install = false;
        if let Ok(mut j) = self.install_job.lock() {
            if j.needs_preview_restart {
                j.needs_preview_restart = false;
                restart_after_install = true;
            }
        }
        if restart_after_install {
            self.driver_info = updater::detect_installed_driver();
            self.status = v4l2::read_card_status();
            let (p, r, f) = v4l2::pick_free_nodes(&self.status);
            self.preview_node = p;
            self.record_node = r;
            self.flashback_node = f;
            if self.driver_info.loaded {
                self.apply_all_controls();
                self.apply_crop();
                self.restart_preview();
                self.toast = format!(
                    "Driver {} installed & active!",
                    self.driver_info
                        .installed_version
                        .as_deref()
                        .unwrap_or("mz0380")
                );
            }
        }

        // Snapshot update check & install status for UI rendering
        let update_snap = self
            .update_check
            .lock()
            .map(|s| s.clone())
            .unwrap_or_default();
        let install_snap = self
            .install_job
            .lock()
            .map(|j| j.clone())
            .unwrap_or_default();
        let update_available_tag: Option<String> = match (
            update_snap.release.as_ref(),
            self.driver_info.installed_version.as_deref(),
        ) {
            (Some(rel), Some(inst)) if updater::is_newer_version(&rel.tag, inst) => {
                Some(rel.tag.clone())
            }
            _ => None,
        };

        // Zero-copy grab of newest Arc<ColorImage> (unlock before GPU upload)
        let mut preview_err: Option<String> = None;
        let mut incoming: Option<(Arc<egui::ColorImage>, u64, f32)> = None;
        let mut active_node: Option<String> = None;
        if let Ok(s) = self.shared.lock() {
            preview_err = s.error.clone();
            active_node = s.active_node.clone();
            if s.seq != self.last_tex_seq {
                if let Some(img) = &s.image {
                    if img.size[0] > 0 && img.size[1] > 0 {
                        incoming = Some((Arc::clone(img), s.seq, s.host_delay_ms));
                    }
                }
            }
        }
        if let Some(node) = active_node {
            if self.preview_node != node {
                self.preview_node = node;
            }
        }
        if let Some((_, seq, delay_ms)) = &incoming {
            self.last_tex_seq = *seq;
            if *delay_ms > 0.0 {
                self.host_delay_ms = if self.host_delay_ms <= 0.01 {
                    *delay_ms
                } else {
                    self.host_delay_ms * 0.75 + *delay_ms * 0.25
                };
            }
        }

        let mut frame_to_present: Option<Arc<egui::ColorImage>> = None;
        if self.preview_delay_ms == 0 {
            let latest_queued = self.preview_delay_queue.pop_back().map(|(_, img)| img);
            if !self.preview_delay_queue.is_empty() {
                self.preview_delay_queue.clear();
            }
            frame_to_present = incoming.map(|(img, _, _)| img).or(latest_queued);
        } else {
            let now = Instant::now();
            if let Some((img, _, _)) = incoming {
                self.preview_delay_queue.push_back((now, img));
                while self.preview_delay_queue.len() > 30 {
                    self.preview_delay_queue.pop_front();
                }
            }
            let target = Duration::from_millis(self.preview_delay_ms as u64);
            while let Some((ts, _)) = self.preview_delay_queue.front() {
                if now.saturating_duration_since(*ts) >= target {
                    if let Some((_, img)) = self.preview_delay_queue.pop_front() {
                        frame_to_present = Some(img);
                    }
                } else {
                    break;
                }
            }
            if !self.preview_delay_queue.is_empty() {
                ctx.request_repaint_after(Duration::from_millis(8));
            }
        }

        if let Some(img) = frame_to_present {
            let filter = if self.scale_filter == 0 {
                egui::TextureOptions::NEAREST
            } else {
                egui::TextureOptions::LINEAR
            };
            let data = egui::ImageData::Color(Arc::clone(&img));
            match &mut self.texture {
                Some(tex) => tex.set(data, filter),
                None => {
                    self.texture = Some(ctx.load_texture("hd60_preview", data, filter));
                }
            }
            self.last_frame = Some(img);
        }

        // Top hardware status, passthrough & audio toolbar (two crisp non-wrapping rows)
        egui::Panel::top("top_bar").show(ui, |ui| {
            // Row 1: Status & Video/TX
            ui.horizontal(|ui| {
                ui.strong(format!("HD60 Pro Studio v{APP_VERSION}"));
                ui.separator();

                let sig = if self.status.source.is_empty() {
                    "NO SIGNAL"
                } else {
                    &self.status.source
                };
                let sig_color = if sig == "NO SIGNAL" || sig == "unlocked" {
                    egui::Color32::from_rgb(220, 90, 90)
                } else {
                    egui::Color32::from_rgb(80, 210, 120)
                };
                ui.colored_label(sig_color, format!("● {sig}"));

                if self.last_tex_seq > 0 && self.host_delay_ms > 0.0 {
                    let delay_txt = if self.host_delay_ms < 10.0 {
                        format!("⚡ {:.1} ms", self.host_delay_ms)
                    } else {
                        format!("⚡ {:.0} ms", self.host_delay_ms)
                    };
                    let delay_color = if self.host_delay_ms <= 12.0 {
                        egui::Color32::from_rgb(120, 215, 155)
                    } else if self.host_delay_ms <= 25.0 {
                        egui::Color32::from_rgb(230, 195, 85)
                    } else {
                        egui::Color32::from_rgb(230, 115, 95)
                    };
                    ui.colored_label(delay_color, delay_txt).on_hover_text(
                        "Live host capture-to-preview delay (V4L2 monotonic timestamp -> RGBA ready)",
                    );
                }

                ui.separator();

                // Downstream monitor name badge + Passthrough Video / Audio toggles
                let mon_badge_full = if !self.status.tx_monitor.is_empty() {
                    if !self.status.tx_sink_mode.is_empty() {
                        format!("🖥 {} ({})", self.status.tx_monitor, self.status.tx_sink_mode)
                    } else {
                        format!("🖥 {}", self.status.tx_monitor)
                    }
                } else if self.status.tx_present {
                    "🖥 TX Sink".into()
                } else {
                    "🖥 No TX".into()
                };
                let mon_badge_short = truncate_label(&mon_badge_full, 28);
                let badge_resp = ui.label(mon_badge_short);
                if !self.status.passthrough.is_empty() {
                    badge_resp.on_hover_text(format!("{mon_badge_full}\n{}", self.status.passthrough));
                } else if mon_badge_full.chars().count() > 28 {
                    badge_resp.on_hover_text(mon_badge_full);
                }

                let txv_btn = egui::Button::new(if self.tx_video_enable {
                    "📺 TX Video ON"
                } else {
                    "📺 TX Video OFF"
                })
                .fill(if self.tx_video_enable {
                    egui::Color32::from_rgb(35, 110, 70)
                } else {
                    egui::Color32::from_rgb(60, 60, 68)
                });
                if ui.add(txv_btn).clicked() {
                    self.tx_video_enable = !self.tx_video_enable;
                    let _ = v4l2::set_ctrl(
                        &self.preview_node,
                        v4l2::MZ0380_CID_TX_VIDEO_ENABLE,
                        i32::from(self.tx_video_enable),
                    );
                    self.mark_dirty();
                    self.toast = format!(
                        "HDMI Passthrough Video {}",
                        if self.tx_video_enable { "ON" } else { "OFF" }
                    );
                }

                let txa_btn = egui::Button::new(if self.tx_audio_enable {
                    "🔊 TX Audio ON"
                } else {
                    "🔇 TX Audio OFF"
                })
                .fill(if self.tx_audio_enable {
                    egui::Color32::from_rgb(35, 110, 70)
                } else {
                    egui::Color32::from_rgb(60, 60, 68)
                });
                if ui.add(txa_btn).clicked() {
                    self.tx_audio_enable = !self.tx_audio_enable;
                    let _ = v4l2::set_ctrl(
                        &self.preview_node,
                        v4l2::MZ0380_CID_TX_AUDIO_ENABLE,
                        i32::from(self.tx_audio_enable),
                    );
                    self.mark_dirty();
                    self.toast = format!(
                        "HDMI Passthrough Audio {}",
                        if self.tx_audio_enable { "ON" } else { "OFF" }
                    );
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui
                        .selectable_label(self.show_controls, "⚙ Controls")
                        .clicked()
                    {
                        self.show_controls = !self.show_controls;
                        self.mark_dirty();
                    }
                    if !self.driver_info.loaded && self.driver_info.installed_version.is_none() {
                        let inst_btn = egui::Button::new("⬇ Install Driver")
                            .fill(egui::Color32::from_rgb(35, 130, 75));
                        if ui
                            .add(inst_btn)
                            .on_hover_text("Download and install the mz0380 kernel driver")
                            .clicked()
                        {
                            self.show_driver_modal = true;
                        }
                    } else if let Some(tag) = &update_available_tag {
                        let upd_btn = egui::Button::new(format!("⬆ Update Driver ({tag})"))
                            .fill(egui::Color32::from_rgb(40, 105, 185));
                        if ui
                            .add(upd_btn)
                            .on_hover_text(format!("A newer mz0380 driver ({tag}) is available on GitHub"))
                            .clicked()
                        {
                            self.show_driver_modal = true;
                        }
                    } else if install_snap.running {
                        if ui.button("⏳ Installing...").clicked() {
                            self.show_driver_modal = true;
                        }
                    }
                    ui.label(format!("Spawns: {}", self.status.spawns));
                    egui::ComboBox::from_id_salt("res_combo")
                        .selected_text(self.preview_res.label())
                        .show_ui(ui, |ui| {
                            for res in PreviewRes::ALL {
                                if ui
                                    .selectable_value(&mut self.preview_res, res, res.label())
                                    .clicked()
                                {
                                    self.restart_preview();
                                    self.mark_dirty();
                                }
                            }
                        });
                });
            });

            ui.separator();

            // Row 2: Audio Monitor, Output Device, Bluetooth Sync Toggle & Live VU Meter
            ui.horizontal(|ui| {
                let mon_btn = egui::Button::new(if self.audio_listening {
                    "🔊 Audio Monitor ON"
                } else {
                    "🔇 Audio Monitor OFF"
                })
                .fill(if self.audio_listening {
                    egui::Color32::from_rgb(30, 130, 75)
                } else {
                    egui::Color32::from_rgb(75, 52, 58)
                });
                if ui
                    .add(mon_btn)
                    .on_hover_text("Monitor HD60 Pro HDMI game audio on your PC headphones/speakers (clock-decoupled low-latency playback)")
                    .clicked()
                {
                    self.toggle_audio();
                }

                ui.separator();
                ui.label("Out:");

                let cur_sink_full = self.monitor_sink_label();
                let cur_sink_short = truncate_label(&cur_sink_full, 28);
                let mut top_chosen_sink: Option<String> = None;
                egui::ComboBox::from_id_salt("top_monitor_sink_combo")
                    .width(210.0)
                    .selected_text(cur_sink_short)
                    .show_ui(ui, |ui| {
                        if ui
                            .selectable_label(self.monitor_sink.is_empty(), "System Default")
                            .clicked()
                        {
                            top_chosen_sink = Some(String::new());
                        }
                        for (name, desc) in &self.audio_sinks {
                            if ui
                                .selectable_label(&self.monitor_sink == name, desc)
                                .clicked()
                            {
                                top_chosen_sink = Some(name.clone());
                            }
                        }
                    })
                    .response
                    .on_hover_text(format!("Audio Monitor Output Device:\n{cur_sink_full}"));
                if let Some(sink) = top_chosen_sink {
                    self.select_monitor_sink(sink);
                }

                if ui
                    .button("⟳")
                    .on_hover_text("Refresh audio output devices")
                    .clicked()
                {
                    self.refresh_audio_sinks();
                }

                if self.is_bluetooth_sink() || self.preview_delay_ms > 0 {
                    let sync_on = self.preview_delay_ms > 0;
                    let bt_label = if sync_on {
                        format!("🎧 BT Sync {}ms", self.preview_delay_ms)
                    } else {
                        "⚡ 0ms".into()
                    };
                    let bt_btn = egui::Button::new(bt_label).fill(if sync_on {
                        egui::Color32::from_rgb(45, 95, 160)
                    } else {
                        egui::Color32::from_rgb(55, 58, 68)
                    });
                    if ui
                        .add(bt_btn)
                        .on_hover_text(PREVIEW_SYNC_TOOLTIP)
                        .clicked()
                    {
                        if sync_on {
                            self.set_preview_delay_ms(0);
                        } else {
                            self.set_preview_delay_ms(180);
                        }
                    }
                }

                ui.separator();

                // Live Stereo L/R Peak VU Meter
                let (pl, pr, dl, dr, active) = self.audio_meter.levels();
                draw_vu_meter(ui, pl, pr, dl, dr, active);
            });
        });

        // Bottom Elgato-style transport bar
        egui::Panel::bottom("bottom_bar").show(ui, |ui| {
            ui.horizontal_wrapped(|ui| {
                // Record
                let rec_on = self.rec_child.is_some();
                let use_mkv = self.separate_mic_track && !self.selected_mic.is_empty();
                let rec_label = if let Some(t) = self.rec_started {
                    let secs = t.elapsed().as_secs();
                    format!("■ Stop ({:02}:{:02})", secs / 60, secs % 60)
                } else if use_mkv {
                    "● Record MKV".into()
                } else {
                    "● Record MP4".into()
                };
                let rec_btn = egui::Button::new(rec_label).fill(if rec_on {
                    egui::Color32::from_rgb(190, 40, 40)
                } else {
                    egui::Color32::from_rgb(55, 55, 65)
                });
                if ui.add(rec_btn).clicked() {
                    self.toggle_record();
                }

                // Flashback duration selector + toggle + save clip (F9)
                let fb_on = self.flashback_child.is_some();
                ui.add_enabled_ui(!fb_on, |ui| {
                    egui::ComboBox::from_id_salt("fb_dur_combo")
                        .width(56.0)
                        .selected_text(self.flashback_duration.label())
                        .show_ui(ui, |ui| {
                            for dur in FlashbackDuration::ALL {
                                if ui
                                    .selectable_value(
                                        &mut self.flashback_duration,
                                        dur,
                                        dur.label(),
                                    )
                                    .clicked()
                                {
                                    self.mark_dirty();
                                }
                            }
                        });
                });

                if ui
                    .selectable_label(fb_on, if fb_on { "↺ Flashback ON" } else { "↺ Flashback" })
                    .clicked()
                {
                    self.toggle_flashback();
                }
                if fb_on {
                    let saving = self.flashback_saving.load(Ordering::Relaxed);
                    let lbl = if saving {
                        "⏳ Merging..."
                    } else {
                        "💾 Save Clip (F9)"
                    };
                    if ui.add_enabled(!saving, egui::Button::new(lbl)).clicked() {
                        self.save_flashback_clip();
                    }
                }

                // Screenshot
                if ui.button("📷 Screenshot").clicked() {
                    self.take_screenshot();
                }

                // Stream RTMP
                let st_on = self.stream_child.is_some();
                if ui
                    .selectable_label(
                        self.show_stream_panel || st_on,
                        if st_on { "📡 LIVE" } else { "📡 Stream" },
                    )
                    .clicked()
                {
                    self.show_stream_panel = !self.show_stream_panel;
                }

                ui.separator();
                ui.label(&self.toast);
            });

            if self.show_stream_panel {
                ui.separator();
                ui.horizontal(|ui| {
                    ui.label("RTMP URL:");
                    if ui
                        .add(egui::TextEdit::singleline(&mut self.stream_url).desired_width(220.0))
                        .changed()
                    {
                        self.mark_dirty();
                    }
                    ui.label("Key:");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.stream_key)
                            .password(true)
                            .desired_width(180.0),
                    );
                    let live = self.stream_child.is_some();
                    if ui
                        .button(if live { "Stop Stream" } else { "Go Live" })
                        .clicked()
                    {
                        self.toggle_stream();
                    }
                });
            }
        });

        // Right studio controls sidebar
        if self.show_controls {
            egui::Panel::right("controls_panel")
                .default_size(290.0)
                .show(ui, |ui| {
                    egui::ScrollArea::vertical().show(ui, |ui| {
                        // 1. Console Presets
                        egui::CollapsingHeader::new("Console Presets")
                            .default_open(true)
                            .show(ui, |ui| {
                                for preset in ConsolePreset::ALL {
                                    if ui
                                        .add_sized([ui.available_width(), 24.0], egui::Button::new(preset.label()))
                                        .clicked()
                                    {
                                        self.apply_preset(preset);
                                    }
                                }
                            });

                        ui.separator();

                        // 2. Encoder & Audio Suite
                        egui::CollapsingHeader::new("Encoder & Audio")
                            .default_open(true)
                            .show(ui, |ui| {
                                ui.label("Video Encoder:");
                                let mut enc_dirty = false;
                                egui::ComboBox::from_id_salt("encoder_combo")
                                    .width(ui.available_width())
                                    .selected_text(self.encoder.label())
                                    .show_ui(ui, |ui| {
                                        for &enc in &self.available_encoders {
                                            if ui
                                                .selectable_value(
                                                    &mut self.encoder,
                                                    enc,
                                                    enc.label(),
                                                )
                                                .clicked()
                                            {
                                                enc_dirty = true;
                                            }
                                        }
                                    });
                                if enc_dirty {
                                    self.mark_dirty();
                                }

                                if ui
                                    .add(
                                        egui::Slider::new(&mut self.bitrate_mbps, 0.5..=60.0)
                                            .fixed_decimals(1)
                                            .text("Mbps"),
                                    )
                                    .changed()
                                {
                                    self.apply_encoder_ctrls();
                                    self.mark_dirty();
                                }

                                if ui
                                    .add(egui::Slider::new(&mut self.gop, 1..=255).text("GOP"))
                                    .changed()
                                {
                                    self.apply_encoder_ctrls();
                                    self.mark_dirty();
                                }

                                ui.add_space(6.0);
                                ui.strong("Audio Monitor");
                                let side_mon_btn = egui::Button::new(if self.audio_listening {
                                    "🔊 Audio Monitor ON"
                                } else {
                                    "🔇 Audio Monitor OFF"
                                })
                                .fill(if self.audio_listening {
                                    egui::Color32::from_rgb(30, 130, 75)
                                } else {
                                    egui::Color32::from_rgb(75, 52, 58)
                                });
                                if ui
                                    .add_sized([ui.available_width(), 26.0], side_mon_btn)
                                    .clicked()
                                {
                                    self.toggle_audio();
                                }

                                ui.horizontal(|ui| {
                                    let cur_sink_full = self.monitor_sink_label();
                                    let cur_sink_short = truncate_label(&cur_sink_full, 28);
                                    let mut side_chosen_sink: Option<String> = None;
                                    egui::ComboBox::from_id_salt("side_monitor_sink_combo")
                                        .width((ui.available_width() - 32.0).max(110.0))
                                        .selected_text(cur_sink_short)
                                        .show_ui(ui, |ui| {
                                            if ui
                                                .selectable_label(
                                                    self.monitor_sink.is_empty(),
                                                    "System Default",
                                                )
                                                .clicked()
                                            {
                                                side_chosen_sink = Some(String::new());
                                            }
                                            for (name, desc) in &self.audio_sinks {
                                                if ui
                                                    .selectable_label(
                                                        &self.monitor_sink == name,
                                                        desc,
                                                    )
                                                    .clicked()
                                                {
                                                    side_chosen_sink = Some(name.clone());
                                                }
                                            }
                                        })
                                        .response
                                        .on_hover_text(format!(
                                            "Audio Monitor Output Device:\n{cur_sink_full}"
                                        ));
                                    if let Some(sink) = side_chosen_sink {
                                        self.select_monitor_sink(sink);
                                    }
                                    if ui
                                        .button("⟳")
                                        .on_hover_text("Refresh audio output devices")
                                        .clicked()
                                    {
                                        self.refresh_audio_sinks();
                                    }
                                });

                                ui.add_space(4.0);
                                let preview_sync_resp = ui
                                    .add(
                                        egui::Slider::new(&mut self.preview_delay_ms, 0..=300)
                                            .suffix(" ms")
                                            .text("Preview Sync"),
                                    )
                                    .on_hover_text(PREVIEW_SYNC_TOOLTIP);
                                if preview_sync_resp.changed() {
                                    if self.preview_delay_ms == 0 {
                                        self.preview_delay_queue.clear();
                                    }
                                    self.mark_dirty();
                                }
                                ui.horizontal(|ui| {
                                    if ui
                                        .selectable_label(self.preview_delay_ms == 0, "0 ms")
                                        .on_hover_text(PREVIEW_SYNC_TOOLTIP)
                                        .clicked()
                                    {
                                        self.set_preview_delay_ms(0);
                                    }
                                    if ui
                                        .selectable_label(self.preview_delay_ms == 180, "BT 180 ms")
                                        .on_hover_text(PREVIEW_SYNC_TOOLTIP)
                                        .clicked()
                                    {
                                        self.set_preview_delay_ms(180);
                                    }
                                });

                                ui.add_space(4.0);
                                if ui
                                    .add(
                                        egui::Slider::new(&mut self.audio_sync_ms, -500..=500)
                                            .suffix(" ms")
                                            .text("A/V Sync"),
                                    )
                                    .changed()
                                {
                                    self.mark_dirty();
                                }

                                ui.add_space(4.0);
                                if ui
                                    .checkbox(
                                        &mut self.separate_mic_track,
                                        "Separate Mic Track (MKV)",
                                    )
                                    .changed()
                                {
                                    self.mark_dirty();
                                }
                                if self.separate_mic_track {
                                    ui.horizontal(|ui| {
                                        let cur_label = self
                                            .mic_sources
                                            .iter()
                                            .find(|(d, _)| d == &self.selected_mic)
                                            .map(|(_, l)| l.as_str())
                                            .unwrap_or("No mic detected");
                                        let mut mic_dirty = false;
                                        egui::ComboBox::from_id_salt("mic_combo")
                                            .width((ui.available_width() - 32.0).max(100.0))
                                            .selected_text(cur_label)
                                            .show_ui(ui, |ui| {
                                                for (dev, lbl) in &self.mic_sources {
                                                    if ui
                                                        .selectable_value(
                                                            &mut self.selected_mic,
                                                            dev.clone(),
                                                            lbl,
                                                        )
                                                        .clicked()
                                                    {
                                                        mic_dirty = true;
                                                    }
                                                }
                                            });
                                        if mic_dirty {
                                            self.mark_dirty();
                                        }
                                        if ui.button("↻").on_hover_text("Refresh PipeWire microphones").clicked() {
                                            self.mic_sources = list_mic_sources();
                                            if !self
                                                .mic_sources
                                                .iter()
                                                .any(|(d, _)| d == &self.selected_mic)
                                            {
                                                self.selected_mic = self
                                                    .mic_sources
                                                    .first()
                                                    .map(|(d, _)| d.clone())
                                                    .unwrap_or_default();
                                            }
                                        }
                                    });
                                }
                            });

                        ui.separator();

                        // 3. Picture & Retro
                        egui::CollapsingHeader::new("Picture & Retro")
                            .default_open(true)
                            .show(ui, |ui| {
                                let mut procamp_changed = false;
                                procamp_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.brightness, -128..=127)
                                            .text("Brightness"),
                                    )
                                    .changed();
                                procamp_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.contrast, 0..=255)
                                            .text("Contrast"),
                                    )
                                    .changed();
                                procamp_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.saturation, 0..=255)
                                            .text("Saturation"),
                                    )
                                    .changed();
                                procamp_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.hue, -180..=180).text("Hue"),
                                    )
                                    .changed();
                                if procamp_changed {
                                    self.apply_procamp();
                                    self.mark_dirty();
                                }
                                if ui.button("Reset Picture").clicked() {
                                    self.brightness = 0;
                                    self.contrast = 128;
                                    self.saturation = 128;
                                    self.hue = 0;
                                    self.apply_procamp();
                                    self.mark_dirty();
                                }

                                ui.add_space(6.0);
                                ui.horizontal(|ui| {
                                    ui.label("Aspect:");
                                    egui::ComboBox::from_id_salt("aspect_combo")
                                        .selected_text(ASPECT_LABELS[self.aspect_mode as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in ASPECT_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.aspect_mode,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_ASPECT_MODE,
                                                        self.aspect_mode,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("Scaler:");
                                    egui::ComboBox::from_id_salt("scale_combo")
                                        .selected_text(SCALE_LABELS[self.scale_filter as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in SCALE_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.scale_filter,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_SCALE_FILTER,
                                                        self.scale_filter,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("Deint.:");
                                    egui::ComboBox::from_id_salt("deint_combo")
                                        .selected_text(DEINT_LABELS[self.deinterlace_mode as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in DEINT_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.deinterlace_mode,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_DEINTERLACE,
                                                        self.deinterlace_mode,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("No-Sig:");
                                    egui::ComboBox::from_id_salt("nosig_combo")
                                        .selected_text(
                                            NOSIG_LABELS[self.no_signal_pattern as usize],
                                        )
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in NOSIG_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.no_signal_pattern,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_NO_SIGNAL_PATTERN,
                                                        self.no_signal_pattern,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    if ui.checkbox(&mut self.hflip, "H-Flip").changed() {
                                        let _ = v4l2::set_ctrl(
                                            &self.preview_node,
                                            v4l2::V4L2_CID_HFLIP,
                                            i32::from(self.hflip),
                                        );
                                        self.mark_dirty();
                                    }
                                    if ui.checkbox(&mut self.vflip, "V-Flip").changed() {
                                        let _ = v4l2::set_ctrl(
                                            &self.preview_node,
                                            v4l2::V4L2_CID_VFLIP,
                                            i32::from(self.vflip),
                                        );
                                        self.mark_dirty();
                                    }
                                });

                                ui.add_space(6.0);
                                ui.strong("Overscan Crop (px)");
                                let mut crop_changed = false;
                                crop_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.crop_left, 0..=200)
                                            .step_by(2.0)
                                            .text("Left"),
                                    )
                                    .changed();
                                crop_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.crop_right, 0..=200)
                                            .step_by(2.0)
                                            .text("Right"),
                                    )
                                    .changed();
                                crop_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.crop_top, 0..=200)
                                            .step_by(2.0)
                                            .text("Top"),
                                    )
                                    .changed();
                                crop_changed |= ui
                                    .add(
                                        egui::Slider::new(&mut self.crop_bottom, 0..=200)
                                            .step_by(2.0)
                                            .text("Bottom"),
                                    )
                                    .changed();
                                if crop_changed {
                                    self.apply_crop();
                                    self.mark_dirty();
                                }
                                if ui.button("Reset Crop").clicked() {
                                    self.crop_left = 0;
                                    self.crop_right = 0;
                                    self.crop_top = 0;
                                    self.crop_bottom = 0;
                                    self.apply_crop();
                                    self.mark_dirty();
                                }
                            });

                        ui.separator();

                        // 4. Color & Passthrough
                        egui::CollapsingHeader::new("Color & Passthrough")
                            .default_open(true)
                            .show(ui, |ui| {
                                ui.horizontal(|ui| {
                                    ui.label("Range:");
                                    egui::ComboBox::from_id_salt("rgb_range_combo")
                                        .selected_text(RGB_RANGE_LABELS[self.rgb_range as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in RGB_RANGE_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.rgb_range,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::V4L2_CID_DV_RX_RGB_RANGE,
                                                        self.rgb_range,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("Matrix:");
                                    egui::ComboBox::from_id_salt("cmatrix_combo")
                                        .selected_text(
                                            COLOR_MATRIX_LABELS[self.color_matrix as usize],
                                        )
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in
                                                COLOR_MATRIX_LABELS.iter().enumerate()
                                            {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.color_matrix,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_COLOR_MATRIX,
                                                        self.color_matrix,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("In CSC:");
                                    egui::ComboBox::from_id_salt("icsc_combo")
                                        .selected_text(INPUT_CSC_LABELS[self.input_csc as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in INPUT_CSC_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.input_csc,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_INPUT_CSC,
                                                        self.input_csc,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });

                                ui.horizontal(|ui| {
                                    ui.label("TX Out:");
                                    egui::ComboBox::from_id_salt("tx_color_combo")
                                        .selected_text(TX_COLOR_LABELS[self.tx_color_mode as usize])
                                        .show_ui(ui, |ui| {
                                            for (idx, lbl) in TX_COLOR_LABELS.iter().enumerate() {
                                                if ui
                                                    .selectable_value(
                                                        &mut self.tx_color_mode,
                                                        idx as i32,
                                                        *lbl,
                                                    )
                                                    .clicked()
                                                {
                                                    let _ = v4l2::set_ctrl(
                                                        &self.preview_node,
                                                        v4l2::MZ0380_CID_TX_COLOR_MODE,
                                                        self.tx_color_mode,
                                                    );
                                                    self.mark_dirty();
                                                }
                                            }
                                        });
                                });
                            });

                        ui.separator();

                        // 5. Driver & Updates
                        egui::CollapsingHeader::new("Driver & Updates")
                            .default_open(!self.driver_info.loaded || update_available_tag.is_some())
                            .show(ui, |ui| {
                                let installed_lbl = match (
                                    self.driver_info.loaded,
                                    self.driver_info.installed_version.as_deref(),
                                ) {
                                    (true, Some(v)) => {
                                        format!("Installed: v{} (active)", updater::normalize_version(v))
                                    }
                                    (true, None) => "Installed: active".into(),
                                    (false, Some(v)) => format!(
                                        "Installed: v{} (not loaded)",
                                        updater::normalize_version(v)
                                    ),
                                    (false, None) => "Installed: Not installed".into(),
                                };
                                ui.small(installed_lbl);

                                if update_snap.checking {
                                    ui.small("Latest: Checking GitHub...");
                                } else if let Some(rel) = &update_snap.release {
                                    if let Some(tag) = &update_available_tag {
                                        ui.colored_label(
                                            egui::Color32::from_rgb(120, 195, 255),
                                            format!("Update available: {tag}"),
                                        );
                                    } else {
                                        ui.small(format!("Latest: {} (up to date)", rel.tag));
                                    }
                                } else if let Some(err) = &update_snap.error {
                                    ui.colored_label(
                                        egui::Color32::from_rgb(220, 140, 100),
                                        format!("Check failed: {}", truncate_label(err, 42)),
                                    );
                                }

                                ui.horizontal(|ui| {
                                    if ui
                                        .add_enabled(
                                            !update_snap.checking,
                                            egui::Button::new("Check Updates"),
                                        )
                                        .clicked()
                                    {
                                        self.check_driver_updates();
                                    }

                                    let action_lbl = if self.driver_info.installed_version.is_none()
                                        && !self.driver_info.loaded
                                    {
                                        "Install Driver"
                                    } else if let Some(tag) = &update_available_tag {
                                        if tag.len() <= 10 {
                                            "Update Driver"
                                        } else {
                                            "Update"
                                        }
                                    } else {
                                        "Reinstall"
                                    };
                                    if ui.button(action_lbl).clicked() {
                                        self.show_driver_modal = true;
                                    }
                                });
                            });

                        ui.separator();

                        // 6. Hardware Info
                        egui::CollapsingHeader::new("Hardware Info")
                            .default_open(false)
                            .show(ui, |ui| {
                                if !self.status.firmware.is_empty() {
                                    ui.small(format!(
                                        "Card ({}): {}",
                                        if self.status.ready { "ready" } else { "init" },
                                        self.status.firmware
                                    ));
                                }
                                if self.status.tx_present {
                                    ui.small(format!(
                                        "TX: {} ({}, {}B EDID) vid={} aud={} color={}{}",
                                        if self.status.tx_monitor.is_empty() {
                                            "unprobed"
                                        } else {
                                            &self.status.tx_monitor
                                        },
                                        if self.status.tx_sink_mode.is_empty() {
                                            "HDMI"
                                        } else {
                                            &self.status.tx_sink_mode
                                        },
                                        self.status.tx_edid_bytes,
                                        if self.status.tx_video_enabled { "on" } else { "off" },
                                        if self.status.tx_audio_enabled { "on" } else { "off" },
                                        if self.status.tx_color.is_empty() {
                                            "auto"
                                        } else {
                                            &self.status.tx_color
                                        },
                                        if self.status.tx_muted { " [muted]" } else { "" }
                                    ));
                                }
                                ui.small(format!(
                                    "Frames: {} | Audio periods: {}",
                                    self.status.raw_frames, self.status.audio_periods
                                ));
                                if !self.status.audio_info.is_empty() {
                                    ui.small(format!("Audio: {}", self.status.audio_info));
                                }
                                ui.small("Capture Nodes:");
                                for n in &self.status.nodes {
                                    ui.monospace(n);
                                }
                            });
                    });
                });
        }

        // Main aspect-locked live preview
        egui::CentralPanel::default().show(ui, |ui| {
            let avail = ui.available_size();
            if let Some(tex) = &self.texture {
                let sz = tex.size_vec2();
                let scale = (avail.x / sz.x).min(avail.y / sz.y).max(0.01);
                let draw_sz = sz * scale;
                ui.centered_and_justified(|ui| {
                    ui.image((tex.id(), draw_sz));
                });
            } else if !self.driver_info.loaded {
                ui.vertical_centered(|ui| {
                    ui.add_space((avail.y * 0.24).max(32.0));
                    if let Some(v) = &self.driver_info.installed_version {
                        ui.heading(format!(
                            "HD60 Pro Driver (v{}) Is Installed But Not Loaded",
                            updater::normalize_version(v)
                        ));
                        ui.add_space(6.0);
                        ui.label(
                            "If Secure Boot is enabled, finish the one-time MOK key enrollment and reboot.",
                        );
                    } else {
                        ui.heading("Elgato HD60 Pro Driver Not Installed");
                        ui.add_space(6.0);
                        if self.driver_info.pci_card_present {
                            ui.colored_label(
                                egui::Color32::from_rgb(90, 215, 130),
                                "Elgato HD60 Pro PCIe card detected!",
                            );
                        } else {
                            ui.label(
                                "Install the open-source mz0380 kernel driver to start capturing.",
                            );
                        }
                    }
                    ui.add_space(14.0);
                    let btn_txt = match update_snap.release.as_ref() {
                        Some(rel) => format!("⬇ Install Driver ({})", rel.tag),
                        None => "⬇ Install Driver".to_string(),
                    };
                    let install_btn = egui::Button::new(
                        egui::RichText::new(btn_txt).size(16.0).strong(),
                    )
                    .fill(egui::Color32::from_rgb(35, 130, 75))
                    .min_size(egui::vec2(220.0, 38.0));
                    if ui.add_enabled(!install_snap.running, install_btn).clicked() {
                        self.begin_driver_install();
                    }
                    if install_snap.running {
                        ui.add_space(8.0);
                        ui.label(&install_snap.status_line);
                        if ui.button("Show Installer Progress").clicked() {
                            self.show_driver_modal = true;
                        }
                    }
                });
            } else if let Some(err) = preview_err {
                ui.centered_and_justified(|ui| {
                    ui.colored_label(egui::Color32::LIGHT_RED, format!("Preview error: {err}"));
                });
            } else {
                ui.centered_and_justified(|ui| {
                    ui.label("Connecting to Elgato HD60 Pro...");
                });
            }
        });

        // In-app Driver Installer & Updater modal
        if self.show_driver_modal {
            let mut open = self.show_driver_modal;
            let mut trigger_install = false;
            let mut trigger_check = false;

            egui::Window::new("Elgato HD60 Pro Driver Installer & Updater")
                .open(&mut open)
                .collapsible(false)
                .resizable(true)
                .default_width(560.0)
                .show(&ctx, |ui| {
                    let installed_str = match (
                        self.driver_info.loaded,
                        self.driver_info.installed_version.as_deref(),
                    ) {
                        (true, Some(v)) => format!("v{} (loaded)", updater::normalize_version(v)),
                        (true, None) => "loaded".into(),
                        (false, Some(v)) => {
                            format!("v{} (installed, not loaded)", updater::normalize_version(v))
                        }
                        (false, None) => "Not installed".into(),
                    };
                    let latest_str = if update_snap.checking {
                        "Checking GitHub...".into()
                    } else if let Some(rel) = &update_snap.release {
                        rel.tag.clone()
                    } else if let Some(err) = &update_snap.error {
                        format!("Unavailable ({})", truncate_label(err, 45))
                    } else {
                        "Not checked yet".into()
                    };
                    let pkg_kind = if self.driver_info.has_deb_installer {
                        "Debian/Ubuntu/Mint (.deb DKMS package)"
                    } else {
                        "Universal Linux (.run DKMS installer)"
                    };

                    ui.label(format!("Installed driver: {installed_str}"));
                    ui.label(format!("Latest release:   {latest_str}"));
                    ui.small(format!("Package format:   {pkg_kind}"));

                    ui.add_space(6.0);
                    ui.horizontal(|ui| {
                        let primary_lbl = if self.driver_info.installed_version.is_none()
                            && !self.driver_info.loaded
                        {
                            "Install Driver"
                        } else if update_available_tag.is_some() {
                            "Update Driver Now"
                        } else {
                            "Reinstall Driver"
                        };
                        let primary_btn = egui::Button::new(primary_lbl)
                            .fill(egui::Color32::from_rgb(35, 130, 75));
                        if ui
                            .add_enabled(!install_snap.running, primary_btn)
                            .clicked()
                        {
                            trigger_install = true;
                        }
                        if ui
                            .add_enabled(
                                !update_snap.checking && !install_snap.running,
                                egui::Button::new("Check Again"),
                            )
                            .clicked()
                        {
                            trigger_check = true;
                        }
                        if let Some(rel) = &update_snap.release {
                            ui.hyperlink_to("Release Notes", &rel.html_url);
                        } else {
                            ui.hyperlink_to("GitHub Releases", updater::GITHUB_RELEASES_URL);
                        }
                    });

                    if !install_snap.status_line.is_empty() {
                        ui.add_space(8.0);
                        ui.horizontal(|ui| {
                            if install_snap.running {
                                ui.spinner();
                            }
                            let color = if install_snap.finished && !install_snap.success {
                                egui::Color32::LIGHT_RED
                            } else if install_snap.needs_mok_enroll {
                                egui::Color32::from_rgb(240, 200, 90)
                            } else if install_snap.finished && install_snap.success {
                                egui::Color32::from_rgb(90, 215, 130)
                            } else {
                                egui::Color32::WHITE
                            };
                            ui.colored_label(color, &install_snap.status_line);
                        });
                    }

                    if install_snap.needs_mok_enroll {
                        if let Some(mok_cmd) = &install_snap.mok_command {
                            ui.add_space(6.0);
                            egui::Frame::group(ui.style()).show(ui, |ui| {
                                ui.colored_label(
                                    egui::Color32::from_rgb(240, 200, 90),
                                    "Secure Boot One-Time Step:",
                                );
                                ui.small(
                                    "Run this in a terminal, set a one-time password, then reboot and pick Enroll MOK on the blue screen:",
                                );
                                ui.horizontal(|ui| {
                                    ui.monospace(mok_cmd);
                                    if ui.button("Copy").clicked() {
                                        ctx.copy_text(mok_cmd.clone());
                                        self.toast = "Copied MOK enrollment command".into();
                                    }
                                });
                            });
                        }
                    }

                    if !install_snap.log_lines.is_empty() {
                        ui.add_space(8.0);
                        egui::ScrollArea::vertical()
                            .max_height(220.0)
                            .stick_to_bottom(true)
                            .show(ui, |ui| {
                                for line in &install_snap.log_lines {
                                    ui.monospace(line);
                                }
                            });
                    }
                });

            self.show_driver_modal = open;
            if trigger_install {
                self.begin_driver_install();
            }
            if trigger_check {
                self.check_driver_updates();
            }
        }
    }
}

fn main() -> eframe::Result {
    if std::env::args().any(|a| a == "--apply-only") {
        apply_saved_settings_headless();
        return Ok(());
    }
    if std::env::args().any(|a| a == "--check-update") {
        let info = updater::detect_installed_driver();
        println!(
            "installed: loaded={} version={} pci={} deb={}",
            info.loaded,
            info.installed_version.as_deref().unwrap_or("none"),
            info.pci_card_present,
            info.has_deb_installer
        );
        match updater::fetch_latest_release() {
            Ok(rel) => {
                let newer = info
                    .installed_version
                    .as_deref()
                    .map(|v| updater::is_newer_version(&rel.tag, v))
                    .unwrap_or(true);
                println!("latest: {} (update_available={})", rel.tag, newer);
                if let Some(d) = rel.deb {
                    println!("  deb: {} sha256={:?}", d.name, d.sha256);
                }
                if let Some(r) = rel.run {
                    println!("  run: {} sha256={:?}", r.name, r.sha256);
                }
            }
            Err(e) => eprintln!("update check failed: {e}"),
        }
        return Ok(());
    }
    let mut opts = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([1240.0, 760.0])
            .with_title(format!("Elgato HD60 Pro Studio v{APP_VERSION} (Linux)")),
        ..Default::default()
    };
    // Hardware-paced V4L2 capture drives repaints; disable VSync swapchain stall for lowest latency
    opts.wgpu_options.surface.present_mode = eframe::wgpu::PresentMode::AutoNoVsync;
    opts.wgpu_options.surface.desired_maximum_frame_latency = Some(1);
    eframe::run_native(
        "Elgato HD60 Pro Studio",
        opts,
        Box::new(|cc| Ok(Box::new(Hd60StudioApp::new(cc.egui_ctx.clone())))),
    )
}
