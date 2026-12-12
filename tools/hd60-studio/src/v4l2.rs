use std::ffi::CString;
use std::fs;
use std::os::unix::io::RawFd;
use std::ptr;
use std::slice;

// Verified x86_64 Linux videodev2.h ioctl numbers & struct sizes
const VIDIOC_S_FMT: libc::c_ulong = 0xc0d0_5605;
const VIDIOC_REQBUFS: libc::c_ulong = 0xc014_5608;
const VIDIOC_QUERYBUF: libc::c_ulong = 0xc058_5609;
const VIDIOC_QBUF: libc::c_ulong = 0xc058_560f;
const VIDIOC_DQBUF: libc::c_ulong = 0xc058_5611;
const VIDIOC_STREAMON: libc::c_ulong = 0x4004_5612;
const VIDIOC_STREAMOFF: libc::c_ulong = 0x4004_5613;
const VIDIOC_G_CTRL: libc::c_ulong = 0xc008_561b;
const VIDIOC_S_CTRL: libc::c_ulong = 0xc008_561c;
const VIDIOC_G_SELECTION: libc::c_ulong = 0xc040_565e;
const VIDIOC_S_SELECTION: libc::c_ulong = 0xc040_565f;

const V4L2_BUF_TYPE_VIDEO_CAPTURE: u32 = 1;
const V4L2_MEMORY_MMAP: u32 = 1;
const V4L2_SEL_TGT_CROP: u32 = 0x0000;
const V4L2_PIX_FMT_YUV420: u32 = u32::from_le_bytes(*b"YU12");

// Standard V4L2 control IDs (linux/v4l2-controls.h)
pub const V4L2_CID_USER_BASE: u32 = 0x0098_0900;
pub const V4L2_CID_BRIGHTNESS: u32 = V4L2_CID_USER_BASE;
pub const V4L2_CID_CONTRAST: u32 = V4L2_CID_USER_BASE + 1;
pub const V4L2_CID_SATURATION: u32 = V4L2_CID_USER_BASE + 2;
pub const V4L2_CID_HUE: u32 = V4L2_CID_USER_BASE + 3;
pub const V4L2_CID_HFLIP: u32 = V4L2_CID_USER_BASE + 20; // 0x00980914
pub const V4L2_CID_VFLIP: u32 = V4L2_CID_USER_BASE + 21; // 0x00980915
pub const V4L2_CID_MPEG_VIDEO_GOP_SIZE: u32 = 0x0099_09cb;
pub const V4L2_CID_MPEG_VIDEO_BITRATE: u32 = 0x0099_09cf;
// V4L2_CID_DV_CLASS_BASE (0x00a00900) + 101
pub const V4L2_CID_DV_RX_RGB_RANGE: u32 = 0x00a0_0965;

// Custom mz0380 v0.6.0-pro V4L2 control IDs (src/mz0380.h)
pub const MZ0380_CID_BASE: u32 = V4L2_CID_USER_BASE + 0x1000; // 0x00981900
pub const MZ0380_CID_COLOR_MATRIX: u32 = MZ0380_CID_BASE;
pub const MZ0380_CID_INPUT_CSC: u32 = MZ0380_CID_BASE + 1;
pub const MZ0380_CID_SCALE_FILTER: u32 = MZ0380_CID_BASE + 2;
pub const MZ0380_CID_ASPECT_MODE: u32 = MZ0380_CID_BASE + 3;
pub const MZ0380_CID_DEINTERLACE: u32 = MZ0380_CID_BASE + 4;
pub const MZ0380_CID_NO_SIGNAL_PATTERN: u32 = MZ0380_CID_BASE + 5;
pub const MZ0380_CID_TX_VIDEO_ENABLE: u32 = MZ0380_CID_BASE + 6;
pub const MZ0380_CID_TX_AUDIO_ENABLE: u32 = MZ0380_CID_BASE + 7;
pub const MZ0380_CID_TX_COLOR_MODE: u32 = MZ0380_CID_BASE + 8;

#[repr(C)]
struct V4l2PixFormat {
    width: u32,
    height: u32,
    pixelformat: u32,
    field: u32,
    bytesperline: u32,
    sizeimage: u32,
    colorspace: u32,
    priv_: u32,
    flags: u32,
    ycbcr_enc: u32,
    quantization: u32,
    xfer_func: u32,
}

#[repr(C)]
struct V4l2Format {
    type_: u32,
    _pad: u32,
    pix: V4l2PixFormat,
    _raw_tail: [u8; 208 - 8 - 48],
}

#[repr(C)]
struct V4l2RequestBuffers {
    count: u32,
    type_: u32,
    memory: u32,
    capabilities: u32,
    flags: u8,
    reserved: [u8; 3],
}

#[repr(C)]
#[derive(Clone, Copy)]
struct V4l2Buffer {
    raw: [u8; 88],
}

impl V4l2Buffer {
    fn zeroed() -> Self {
        Self { raw: [0; 88] }
    }
    fn set_u32(&mut self, off: usize, v: u32) {
        self.raw[off..off + 4].copy_from_slice(&v.to_ne_bytes());
    }
    fn get_u32(&self, off: usize) -> u32 {
        u32::from_ne_bytes(self.raw[off..off + 4].try_into().unwrap())
    }
    fn get_i64(&self, off: usize) -> i64 {
        i64::from_ne_bytes(self.raw[off..off + 8].try_into().unwrap())
    }
}

fn monotonic_now_us() -> i64 {
    let mut ts = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    unsafe {
        libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts);
    }
    (ts.tv_sec as i64) * 1_000_000 + (ts.tv_nsec as i64) / 1_000
}

#[repr(C)]
struct V4l2Control {
    id: u32,
    value: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct CropRect {
    pub left: i32,
    pub top: i32,
    pub width: u32,
    pub height: u32,
}

#[repr(C)]
struct V4l2Selection {
    type_: u32,
    target: u32,
    flags: u32,
    r: CropRect,
    reserved: [u32; 9],
}

// Compile-time ABI checks against x86_64 linux/videodev2.h
const _: () = assert!(std::mem::size_of::<V4l2Format>() == 208);
const _: () = assert!(std::mem::size_of::<V4l2RequestBuffers>() == 20);
const _: () = assert!(std::mem::size_of::<V4l2Buffer>() == 88);
const _: () = assert!(std::mem::size_of::<V4l2Control>() == 8);
const _: () = assert!(std::mem::size_of::<CropRect>() == 16);
const _: () = assert!(std::mem::size_of::<V4l2Selection>() == 64);

#[derive(Clone, Debug, Default)]
pub struct CardStatus {
    pub ready: bool,
    pub firmware: String,
    pub source: String,
    pub source_w: u32,
    pub source_h: u32,
    pub passthrough: String,
    pub tx_present: bool,
    pub tx_monitor: String,
    pub tx_sink_mode: String,
    pub tx_edid_bytes: u32,
    pub tx_muted: bool,
    pub tx_video_enabled: bool,
    pub tx_audio_enabled: bool,
    pub tx_color: String,
    pub spawns: u32,
    pub nodes: Vec<String>,
    pub busy_nodes: Vec<String>,
    pub raw_frames: u64,
    pub audio_periods: u64,
    pub audio_info: String,
}

pub fn is_substream_node(dev_path: &str) -> bool {
    let Some(name) = dev_path.strip_prefix("/dev/") else {
        return false;
    };
    let label_path = format!("/sys/class/video4linux/{name}/name");
    fs::read_to_string(label_path)
        .map(|label| label.to_ascii_lowercase().contains("substream"))
        .unwrap_or(false)
}

pub fn discover_hd60_nodes() -> Vec<String> {
    let mut nodes = Vec::new();
    if let Ok(entries) = fs::read_dir("/sys/class/video4linux") {
        let mut names: Vec<String> = entries
            .flatten()
            .filter_map(|e| e.file_name().into_string().ok())
            .filter(|n| n.starts_with("video"))
            .collect();
        names.sort_by_key(|n| n[5..].parse::<u32>().unwrap_or(999));
        for n in names {
            let label_path = format!("/sys/class/video4linux/{n}/name");
            if let Ok(label) = fs::read_to_string(label_path) {
                if label.contains("HD60 Pro") && !label.to_ascii_lowercase().contains("substream") {
                    nodes.push(format!("/dev/{n}"));
                }
            }
        }
    }
    if nodes.is_empty()
        && fs::metadata("/dev/video0").is_ok()
        && !is_substream_node("/dev/video0")
    {
        nodes.push("/dev/video0".to_string());
    }
    nodes
}

fn parse_passthrough_line(rest: &str, st: &mut CardStatus) {
    let s = rest.trim();
    st.passthrough = s.to_string();
    st.tx_present = !s.is_empty() && !s.starts_with("none");

    // Extract sink='<name>' and optional (<HDMI|DVI>,<N>B)
    if let Some(idx) = s.find("sink='") {
        let after = &s[idx + 6..];
        if let Some(end_quote) = after.find('\'') {
            let name = after[..end_quote].trim();
            if !name.is_empty() && name != "unprobed" {
                st.tx_monitor = name.to_string();
            }
            let tail = after[end_quote + 1..].trim_start();
            if let Some(paren) = tail.strip_prefix('(') {
                if let Some(end_paren) = paren.find(')') {
                    let inner = &paren[..end_paren];
                    for part in inner.split(',') {
                        let p = part.trim();
                        if p.eq_ignore_ascii_case("HDMI") || p.eq_ignore_ascii_case("DVI") {
                            st.tx_sink_mode = p.to_uppercase();
                        } else if let Some(bytes_str) = p.strip_suffix('B') {
                            if let Ok(b) = bytes_str.trim().parse::<u32>() {
                                st.tx_edid_bytes = b;
                            }
                        }
                    }
                }
            }
        }
    }

    st.tx_video_enabled = true;
    st.tx_audio_enabled = true;
    if let Some(idx) = s.find("tx_video=") {
        let tok = s[idx + 9..].split_whitespace().next().unwrap_or("on");
        st.tx_video_enabled = tok != "off" && tok != "0";
    }
    if let Some(idx) = s.find("tx_audio=") {
        let tok = s[idx + 9..].split_whitespace().next().unwrap_or("on");
        st.tx_audio_enabled = tok != "off" && tok != "0";
    }
    if let Some(idx) = s.find("tx_color=") {
        if let Some(tok) = s[idx + 9..].split_whitespace().next() {
            st.tx_color = tok.to_string();
        }
    }
    if let Some(idx) = s.find("muted=") {
        let after = &s[idx + 6..];
        let tok = after.split_whitespace().next().unwrap_or("0");
        st.tx_muted =
            tok == "1" || tok.eq_ignore_ascii_case("true") || tok.eq_ignore_ascii_case("yes");
    }
}

pub fn read_card_status() -> CardStatus {
    let mut st = CardStatus {
        nodes: discover_hd60_nodes(),
        ..Default::default()
    };
    let Ok(txt) = fs::read_to_string("/proc/mz0380-state") else {
        return st;
    };
    for line in txt.lines() {
        let l = line.trim();
        if let Some(rest) = l.strip_prefix("card       :") {
            st.ready = rest.contains("handshake ready");
            st.firmware = rest.trim().to_string();
        } else if l.starts_with("node[") {
            if let Some((_, rhs)) = l.split_once(':') {
                let dev = rhs.trim().split_whitespace().next().unwrap_or("");
                if dev.starts_with("/dev/video") && rhs.contains("(streaming)") {
                    st.busy_nodes.push(dev.to_string());
                }
            }
        } else if let Some(rest) = l.strip_prefix("source     :") {
            let s = rest.trim();
            st.source = s.to_string();
            if let Some((wh, _)) = s.split_once(' ') {
                let clean = wh.trim_end_matches(|c| c == 'p' || c == 'i');
                if let Some((w, h)) = clean.split_once('x') {
                    st.source_w = w.parse().unwrap_or(0);
                    st.source_h = h.parse().unwrap_or(0);
                }
            }
        } else if let Some(rest) = l.strip_prefix("passthrough:") {
            parse_passthrough_line(rest, &mut st);
        } else if let Some(rest) = l.strip_prefix("enc spawns :") {
            st.spawns = rest
                .trim()
                .split_whitespace()
                .next()
                .and_then(|s| s.parse().ok())
                .unwrap_or(0);
        } else if let Some(rest) = l.strip_prefix("raw frames :") {
            st.raw_frames = rest
                .trim()
                .split_whitespace()
                .next()
                .and_then(|s| s.parse().ok())
                .unwrap_or(0);
        } else if let Some(rest) = l.strip_prefix("audio alsa :") {
            if let Some(idx) = rest.find("hw periods") {
                st.audio_periods = rest[..idx]
                    .split_whitespace()
                    .last()
                    .and_then(|s| s.parse().ok())
                    .unwrap_or(0);
            }
        } else if let Some(rest) = l.strip_prefix("audio mix  :").or_else(|| l.strip_prefix("audio mixer:")) {
            st.audio_info = rest.trim().to_string();
        }
    }
    st
}

/// Return discovered HD60 Pro nodes ordered with currently idle nodes first,
/// followed by busy nodes as fallback.
pub fn ordered_idle_nodes(status: &CardStatus) -> Vec<String> {
    let mut out = Vec::with_capacity(status.nodes.len().max(1));
    for n in &status.nodes {
        if !status.busy_nodes.iter().any(|b| b == n) {
            out.push(n.clone());
        }
    }
    for n in &status.nodes {
        if !out.iter().any(|x| x == n) {
            out.push(n.clone());
        }
    }
    if out.is_empty() {
        out.push("/dev/video0".to_string());
    }
    out
}

/// Pick distinct idle nodes for `(preview, record, flashback)` so hd60-studio
/// automatically avoids nodes already held by OBS, Discord, or other apps.
pub fn pick_free_nodes(status: &CardStatus) -> (String, String, String) {
    let ordered = ordered_idle_nodes(status);
    let preview = ordered
        .first()
        .cloned()
        .unwrap_or_else(|| "/dev/video0".into());
    let record = ordered
        .get(1)
        .cloned()
        .unwrap_or_else(|| preview.clone());
    let flashback = ordered
        .get(2)
        .cloned()
        .unwrap_or_else(|| record.clone());
    (preview, record, flashback)
}

/// Pick the best idle node for a background GStreamer job (record/stream/flashback)
/// while avoiding any node in `avoid`.
pub fn pick_idle_node_avoiding(avoid: &[&str]) -> String {
    let status = read_card_status();
    let ordered = ordered_idle_nodes(&status);
    for n in &ordered {
        if !status.busy_nodes.iter().any(|b| b == n) && !avoid.iter().any(|a| *a == n.as_str()) {
            return n.clone();
        }
    }
    for n in &ordered {
        if !avoid.iter().any(|a| *a == n.as_str()) {
            return n.clone();
        }
    }
    ordered
        .into_iter()
        .next()
        .unwrap_or_else(|| "/dev/video0".into())
}

pub fn get_ctrl(device: &str, id: u32) -> Option<i32> {
    let cpath = CString::new(device).ok()?;
    let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK) };
    if fd < 0 {
        return None;
    }
    let mut ctrl = V4l2Control { id, value: 0 };
    let rc = unsafe { libc::ioctl(fd, VIDIOC_G_CTRL, &mut ctrl) };
    unsafe { libc::close(fd) };
    if rc == 0 {
        Some(ctrl.value)
    } else {
        None
    }
}

pub fn set_ctrl(device: &str, id: u32, value: i32) -> Result<(), String> {
    let cpath = CString::new(device).map_err(|e| e.to_string())?;
    let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK) };
    if fd < 0 {
        return Err(format!("open {device} failed"));
    }
    let mut ctrl = V4l2Control { id, value };
    let rc = unsafe { libc::ioctl(fd, VIDIOC_S_CTRL, &mut ctrl) };
    unsafe { libc::close(fd) };
    if rc == 0 {
        Ok(())
    } else {
        Err(format!("VIDIOC_S_CTRL(0x{id:x}) failed"))
    }
}

pub fn get_crop(device: &str) -> Option<CropRect> {
    let cpath = CString::new(device).ok()?;
    let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK) };
    if fd < 0 {
        return None;
    }
    let mut sel = V4l2Selection {
        type_: V4L2_BUF_TYPE_VIDEO_CAPTURE,
        target: V4L2_SEL_TGT_CROP,
        flags: 0,
        r: CropRect::default(),
        reserved: [0; 9],
    };
    let rc = unsafe { libc::ioctl(fd, VIDIOC_G_SELECTION, &mut sel) };
    unsafe { libc::close(fd) };
    if rc == 0 {
        Some(sel.r)
    } else {
        None
    }
}

pub fn set_crop(device: &str, rect: CropRect) -> Result<CropRect, String> {
    let cpath = CString::new(device).map_err(|e| e.to_string())?;
    let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK) };
    if fd < 0 {
        return Err(format!("open {device} failed"));
    }
    let mut sel = V4l2Selection {
        type_: V4L2_BUF_TYPE_VIDEO_CAPTURE,
        target: V4L2_SEL_TGT_CROP,
        flags: 0,
        r: rect,
        reserved: [0; 9],
    };
    let rc = unsafe { libc::ioctl(fd, VIDIOC_S_SELECTION, &mut sel) };
    unsafe { libc::close(fd) };
    if rc == 0 {
        Ok(sel.r)
    } else {
        Err(format!("VIDIOC_S_SELECTION failed on {device}"))
    }
}

struct MmapSlot {
    ptr: *mut u8,
    len: usize,
}

fn unmap_slots(slots: &[MmapSlot]) {
    for s in slots {
        unsafe { libc::munmap(s.ptr as *mut libc::c_void, s.len) };
    }
}

pub struct V4l2Capture {
    fd: RawFd,
    slots: Vec<MmapSlot>,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    streaming: bool,
}

impl V4l2Capture {
    pub fn open_first_available(
        candidates: &[String],
        req_w: u32,
        req_h: u32,
    ) -> Result<(Self, String), String> {
        let mut tried = Vec::new();
        let mut last_err = String::from("no HD60 Pro capture device found");
        let mut all_busy = !candidates.is_empty();

        for dev in candidates {
            if tried.iter().any(|t| t == dev) {
                continue;
            }
            tried.push(dev.clone());
            match Self::open_with_errno(dev, req_w, req_h) {
                Ok(cap) => return Ok((cap, dev.clone())),
                Err((errno, msg)) => {
                    if errno != libc::EBUSY {
                        all_busy = false;
                    }
                    last_err = msg;
                }
            }
        }

        if all_busy && !tried.is_empty() {
            Err("all HD60 Pro capture nodes are busy in other apps".into())
        } else {
            Err(last_err)
        }
    }

    fn open_with_errno(device: &str, req_w: u32, req_h: u32) -> Result<Self, (i32, String)> {
        let cpath = CString::new(device).map_err(|e| (libc::EINVAL, e.to_string()))?;
        let fd = unsafe { libc::open(cpath.as_ptr(), libc::O_RDWR | libc::O_NONBLOCK) };
        if fd < 0 {
            let err = std::io::Error::last_os_error();
            let code = err.raw_os_error().unwrap_or(0);
            return Err((code, format!("cannot open {device} ({err})")));
        }

        let mut fmt = V4l2Format {
            type_: V4L2_BUF_TYPE_VIDEO_CAPTURE,
            _pad: 0,
            pix: V4l2PixFormat {
                width: req_w,
                height: req_h,
                pixelformat: V4L2_PIX_FMT_YUV420,
                field: 0,
                bytesperline: 0,
                sizeimage: 0,
                colorspace: 0,
                priv_: 0,
                flags: 0,
                ycbcr_enc: 0,
                quantization: 0,
                xfer_func: 0,
            },
            _raw_tail: [0; 208 - 8 - 48],
        };
        if unsafe { libc::ioctl(fd, VIDIOC_S_FMT, &mut fmt) } < 0 {
            let err = std::io::Error::last_os_error();
            let code = err.raw_os_error().unwrap_or(0);
            unsafe { libc::close(fd) };
            return Err((code, format!("VIDIOC_S_FMT failed on {device} ({err})")));
        }
        if fmt.pix.pixelformat != V4L2_PIX_FMT_YUV420 {
            let got = fmt.pix.pixelformat.to_le_bytes();
            let fourcc: String = got
                .iter()
                .map(|&b| {
                    if b.is_ascii_graphic() || b == b' ' {
                        b as char
                    } else {
                        '?'
                    }
                })
                .collect();
            unsafe { libc::close(fd) };
            return Err((
                libc::EINVAL,
                format!(
                    "{device} does not support raw YU12 preview (driver returned '{fourcc}' / 0x{:08x})",
                    fmt.pix.pixelformat
                ),
            ));
        }
        let width = fmt.pix.width;
        let height = fmt.pix.height;
        let stride = if fmt.pix.bytesperline >= width {
            fmt.pix.bytesperline
        } else {
            (width + 15) & !15
        };

        let mut req = V4l2RequestBuffers {
            count: 2,
            type_: V4L2_BUF_TYPE_VIDEO_CAPTURE,
            memory: V4L2_MEMORY_MMAP,
            capabilities: 0,
            flags: 0,
            reserved: [0; 3],
        };
        if unsafe { libc::ioctl(fd, VIDIOC_REQBUFS, &mut req) } < 0 || req.count == 0 {
            let err = std::io::Error::last_os_error();
            let code = err.raw_os_error().unwrap_or(0);
            unsafe { libc::close(fd) };
            return Err((code, format!("VIDIOC_REQBUFS failed on {device} ({err})")));
        }

        let mut slots = Vec::with_capacity(req.count as usize);
        for i in 0..req.count {
            let mut buf = V4l2Buffer::zeroed();
            buf.set_u32(0, i); // index
            buf.set_u32(4, V4L2_BUF_TYPE_VIDEO_CAPTURE); // type
            buf.set_u32(60, V4L2_MEMORY_MMAP); // memory
            if unsafe { libc::ioctl(fd, VIDIOC_QUERYBUF, &mut buf) } < 0 {
                let err = std::io::Error::last_os_error();
                let code = err.raw_os_error().unwrap_or(0);
                unmap_slots(&slots);
                unsafe { libc::close(fd) };
                return Err((code, format!("VIDIOC_QUERYBUF failed on {device} ({err})")));
            }
            let offset = buf.get_u32(64) as libc::off_t;
            let len = buf.get_u32(72) as usize;
            let mapped = unsafe {
                libc::mmap(
                    ptr::null_mut(),
                    len,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_SHARED,
                    fd,
                    offset,
                )
            };
            if mapped == libc::MAP_FAILED {
                let err = std::io::Error::last_os_error();
                let code = err.raw_os_error().unwrap_or(0);
                unmap_slots(&slots);
                unsafe { libc::close(fd) };
                return Err((code, format!("mmap failed on {device} ({err})")));
            }
            slots.push(MmapSlot {
                ptr: mapped as *mut u8,
                len,
            });
            if unsafe { libc::ioctl(fd, VIDIOC_QBUF, &mut buf) } < 0 {
                let err = std::io::Error::last_os_error();
                let code = err.raw_os_error().unwrap_or(0);
                unmap_slots(&slots);
                unsafe { libc::close(fd) };
                return Err((code, format!("initial VIDIOC_QBUF failed on {device} ({err})")));
            }
        }

        let mut btype = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if unsafe { libc::ioctl(fd, VIDIOC_STREAMON, &mut btype) } < 0 {
            let err = std::io::Error::last_os_error();
            let code = err.raw_os_error().unwrap_or(0);
            unmap_slots(&slots);
            unsafe { libc::close(fd) };
            return Err((code, format!("VIDIOC_STREAMON failed on {device} ({err})")));
        }

        Ok(Self {
            fd,
            slots,
            width,
            height,
            stride,
            streaming: true,
        })
    }

    /// Wait for a frame via `poll()`, drain all queued V4L2 buffers without converting older
    /// frames, and convert only the single newest buffer directly into `out_rgba` (`width * height * 4`).
    /// Returns `Ok(Some(host_delay_ms))` when a frame was produced, or `Ok(None)` on timeout.
    pub fn grab_latest_rgba(
        &mut self,
        out_rgba: &mut [u8],
        timeout_ms: i32,
    ) -> Result<Option<f32>, String> {
        let mut pfd = libc::pollfd {
            fd: self.fd,
            events: libc::POLLIN,
            revents: 0,
        };
        let pr = unsafe { libc::poll(&mut pfd, 1, timeout_ms) };
        if pr == 0 {
            return Ok(None);
        }
        if pr < 0 {
            let err = std::io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR {
                return Ok(None);
            }
            return Err("poll failed".into());
        }

        // Non-blocking drain: keep only the newest ready buffer, immediately re-queue older ones
        let mut latest: Option<V4l2Buffer> = None;
        loop {
            let mut buf = V4l2Buffer::zeroed();
            buf.set_u32(4, V4L2_BUF_TYPE_VIDEO_CAPTURE);
            buf.set_u32(60, V4L2_MEMORY_MMAP);
            if unsafe { libc::ioctl(self.fd, VIDIOC_DQBUF, &mut buf) } < 0 {
                let err = std::io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK || err == libc::EINTR {
                    break;
                }
                if let Some(mut prev) = latest.take() {
                    let _ = unsafe { libc::ioctl(self.fd, VIDIOC_QBUF, &mut prev) };
                }
                return Err(format!("VIDIOC_DQBUF failed (errno {err})"));
            }
            if let Some(mut older) = latest.replace(buf) {
                let _ = unsafe { libc::ioctl(self.fd, VIDIOC_QBUF, &mut older) };
            }
        }

        let Some(mut buf) = latest else {
            return Ok(None);
        };

        // Kernel v4l2_buffer.timestamp (CLOCK_MONOTONIC): tv_sec @ 24, tv_usec @ 32 on x86_64
        let buf_ts_us = buf.get_i64(24).saturating_mul(1_000_000).saturating_add(buf.get_i64(32));

        let idx = buf.get_u32(0) as usize;
        let bytesused = buf.get_u32(8) as usize;
        let mut converted = false;
        if idx < self.slots.len()
            && bytesused >= (self.stride as usize * self.height as usize * 3) / 2
        {
            let src = unsafe { slice::from_raw_parts(self.slots[idx].ptr, self.slots[idx].len) };
            i420_to_rgba(
                src,
                self.width as usize,
                self.height as usize,
                self.stride as usize,
                out_rgba,
            );
            converted = true;
        }

        let _ = unsafe { libc::ioctl(self.fd, VIDIOC_QBUF, &mut buf) };

        if !converted {
            return Ok(None);
        }

        let host_delay_ms = if buf_ts_us > 0 {
            let diff_us = monotonic_now_us().saturating_sub(buf_ts_us);
            if (0..5_000_000).contains(&diff_us) {
                diff_us as f32 / 1000.0
            } else {
                0.0
            }
        } else {
            0.0
        };

        Ok(Some(host_delay_ms))
    }
}

impl Drop for V4l2Capture {
    fn drop(&mut self) {
        if self.streaming {
            let mut btype = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            let _ = unsafe { libc::ioctl(self.fd, VIDIOC_STREAMOFF, &mut btype) };
        }
        unmap_slots(&self.slots);
        unsafe { libc::close(self.fd) };
    }
}

fn i420_to_rgba_kernel<const RV: i32, const GU: i32, const GV: i32, const BU: i32>(
    y_plane: &[u8],
    u_plane: &[u8],
    v_plane: &[u8],
    w: usize,
    h: usize,
    stride: usize,
    c_stride: usize,
    out: &mut [u8],
) {
    let pairs = w >> 1;
    let has_odd_w = (w & 1) != 0;
    let row_stride_out = w * 4;
    let row_pairs = h >> 1;

    // Process 2x2 pixel blocks so each U/V chroma sample is decoded once for 4 pixels
    for cy in 0..row_pairs {
        let y0_idx = cy * 2;
        let y1_idx = y0_idx + 1;

        let y_row0 = &y_plane[y0_idx * stride..y0_idx * stride + w];
        let y_row1 = &y_plane[y1_idx * stride..y1_idx * stride + w];
        let u_row = &u_plane[cy * c_stride..cy * c_stride + pairs];
        let v_row = &v_plane[cy * c_stride..cy * c_stride + pairs];

        let (dst_row0, dst_row1) =
            out[y0_idx * row_stride_out..(y1_idx + 1) * row_stride_out].split_at_mut(row_stride_out);

        let y0_chunks = y_row0[..pairs * 2].chunks_exact(2);
        let y1_chunks = y_row1[..pairs * 2].chunks_exact(2);
        let d0_chunks = dst_row0[..pairs * 8].chunks_exact_mut(8);
        let d1_chunks = dst_row1[..pairs * 8].chunks_exact_mut(8);

        for (((((yp0, yp1), &ub), &vb), dp0), dp1) in y0_chunks
            .zip(y1_chunks)
            .zip(u_row.iter())
            .zip(v_row.iter())
            .zip(d0_chunks)
            .zip(d1_chunks)
        {
            let uv = ub as i32 - 128;
            let vv = vb as i32 - 128;
            let r_c = RV * vv + 128;
            let g_c = -GU * uv - GV * vv + 128;
            let b_c = BU * uv + 128;

            let l00 = (yp0[0] as i32 - 16).max(0) * 298;
            let l01 = (yp0[1] as i32 - 16).max(0) * 298;
            dp0[0] = ((l00 + r_c) >> 8).clamp(0, 255) as u8;
            dp0[1] = ((l00 + g_c) >> 8).clamp(0, 255) as u8;
            dp0[2] = ((l00 + b_c) >> 8).clamp(0, 255) as u8;
            dp0[3] = 255;
            dp0[4] = ((l01 + r_c) >> 8).clamp(0, 255) as u8;
            dp0[5] = ((l01 + g_c) >> 8).clamp(0, 255) as u8;
            dp0[6] = ((l01 + b_c) >> 8).clamp(0, 255) as u8;
            dp0[7] = 255;

            let l10 = (yp1[0] as i32 - 16).max(0) * 298;
            let l11 = (yp1[1] as i32 - 16).max(0) * 298;
            dp1[0] = ((l10 + r_c) >> 8).clamp(0, 255) as u8;
            dp1[1] = ((l10 + g_c) >> 8).clamp(0, 255) as u8;
            dp1[2] = ((l10 + b_c) >> 8).clamp(0, 255) as u8;
            dp1[3] = 255;
            dp1[4] = ((l11 + r_c) >> 8).clamp(0, 255) as u8;
            dp1[5] = ((l11 + g_c) >> 8).clamp(0, 255) as u8;
            dp1[6] = ((l11 + b_c) >> 8).clamp(0, 255) as u8;
            dp1[7] = 255;
        }

        if has_odd_w && pairs > 0 {
            let uv = u_row[pairs - 1] as i32 - 128;
            let vv = v_row[pairs - 1] as i32 - 128;
            let r_c = RV * vv + 128;
            let g_c = -GU * uv - GV * vv + 128;
            let b_c = BU * uv + 128;
            let o = (w - 1) * 4;

            let l0 = (y_row0[w - 1] as i32 - 16).max(0) * 298;
            dst_row0[o] = ((l0 + r_c) >> 8).clamp(0, 255) as u8;
            dst_row0[o + 1] = ((l0 + g_c) >> 8).clamp(0, 255) as u8;
            dst_row0[o + 2] = ((l0 + b_c) >> 8).clamp(0, 255) as u8;
            dst_row0[o + 3] = 255;

            let l1 = (y_row1[w - 1] as i32 - 16).max(0) * 298;
            dst_row1[o] = ((l1 + r_c) >> 8).clamp(0, 255) as u8;
            dst_row1[o + 1] = ((l1 + g_c) >> 8).clamp(0, 255) as u8;
            dst_row1[o + 2] = ((l1 + b_c) >> 8).clamp(0, 255) as u8;
            dst_row1[o + 3] = 255;
        }
    }

    // Handle odd trailing row if height is odd
    if (h & 1) != 0 && row_pairs > 0 {
        let y_idx = h - 1;
        let cy = row_pairs - 1;
        let y_row = &y_plane[y_idx * stride..y_idx * stride + w];
        let u_row = &u_plane[cy * c_stride..cy * c_stride + pairs];
        let v_row = &v_plane[cy * c_stride..cy * c_stride + pairs];
        let dst_row = &mut out[y_idx * row_stride_out..(y_idx + 1) * row_stride_out];

        for (((yp, &ub), &vb), dp) in y_row[..pairs * 2]
            .chunks_exact(2)
            .zip(u_row.iter())
            .zip(v_row.iter())
            .zip(dst_row[..pairs * 8].chunks_exact_mut(8))
        {
            let uv = ub as i32 - 128;
            let vv = vb as i32 - 128;
            let r_c = RV * vv + 128;
            let g_c = -GU * uv - GV * vv + 128;
            let b_c = BU * uv + 128;

            let l0 = (yp[0] as i32 - 16).max(0) * 298;
            let l1 = (yp[1] as i32 - 16).max(0) * 298;
            dp[0] = ((l0 + r_c) >> 8).clamp(0, 255) as u8;
            dp[1] = ((l0 + g_c) >> 8).clamp(0, 255) as u8;
            dp[2] = ((l0 + b_c) >> 8).clamp(0, 255) as u8;
            dp[3] = 255;
            dp[4] = ((l1 + r_c) >> 8).clamp(0, 255) as u8;
            dp[5] = ((l1 + g_c) >> 8).clamp(0, 255) as u8;
            dp[6] = ((l1 + b_c) >> 8).clamp(0, 255) as u8;
            dp[7] = 255;
        }
    }
}

fn i420_to_rgba(src: &[u8], w: usize, h: usize, stride: usize, out: &mut [u8]) {
    if w == 0 || h == 0 || stride < w || out.len() < w * h * 4 {
        return;
    }
    let luma_size = stride * h;
    let c_stride = stride / 2;
    let c_size = c_stride * (h / 2);
    if c_stride < (w >> 1) || src.len() < luma_size + c_size * 2 {
        return;
    }
    let y_plane = &src[..luma_size];
    let u_plane = &src[luma_size..luma_size + c_size];
    let v_plane = &src[luma_size + c_size..luma_size + c_size * 2];

    if h > 576 {
        // BT.709 (HD)
        i420_to_rgba_kernel::<459, 55, 136, 541>(
            y_plane, u_plane, v_plane, w, h, stride, c_stride, out,
        );
    } else {
        // BT.601 (SD)
        i420_to_rgba_kernel::<409, 100, 208, 516>(
            y_plane, u_plane, v_plane, w, h, stride, c_stride, out,
        );
    }
}
