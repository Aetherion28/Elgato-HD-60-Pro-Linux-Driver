# Elgato HD60 Pro Studio v0.2.2 (Linux)

A lightweight, self-contained Rust companion app for the `mz0380` Linux driver — giving you everything the Elgato Game Capture HD Windows app offers (and more), directly on Linux:

- **Ultra-Low-Latency 60 fps Live Preview ("Instant Gameview")** (zero-dependency pure-Rust V4L2 `MMAP` 2-buffer zero-backlog drain ring, fast 2x2 I420->RGBA conversion, zero-copy `ColorImage` event-driven repaint with VSync disabled, live `⚡ ms` host delay readout, and Native / 1080p / 720p / 480p / VESA resolution presets)
- **Zero-CPU Hardware H.264 Direct Remux Recording** (uses the card's onboard H.264 encoder up to **60 Mbps** at ~1% CPU while raw preview stays smooth on a separate V4L2 node, plus auto-detected **GPU VA-API**, **GPU NVENC**, and **Software x264** options)
- **RAM Flashback Replay Buffer** (selectable 15s / 30s / 60s / 2m / 5m rolling segments in `/dev/shm` for zero SSD wear; press **Save Clip** or **`F9`** for non-blocking lossless single-file `.mkv` export via `ffmpeg` / GStreamer concat)
- **Audio Suite & Bluetooth A/V Sync** (clean two-row top toolbar with prominent **Audio Monitor ON/OFF** toggle using 5 ms / `256/48000` low-latency PipeWire loopback, live-switching **Output Device** sink selector dropdown + refresh, 15 ms low-latency stereo L/R Peak VU meter, live **Preview Sync (0–300 ms)** local video delay buffer + 1-click **🎧 BT Sync 180ms / ⚡ 0ms** toolbar toggle for Bluetooth A2DP speakers without affecting OBS/recordings/passthrough, `-500..+500 ms` recording A/V sync offset slider, and optional **Separate Mic Track** dual-track MKV recording)
- **Picture, Retro, Color & Passthrough Controls** (V4L2 Brightness/Contrast/Saturation/Hue, Aspect Ratio, Nearest Pixel-Sharp vs. Bilinear scaling, per-node Overscan Crop, H/V Flip, Deinterlace Mode, No-Signal Pattern, RGB Range, Color Matrix, Input CSC, and toolbar **TX Video** / **TX Audio** passthrough toggles + downstream monitor badge)
- **1-Click Console Presets** (`Auto`, `Wii / GameCube (4:3 + Crop)`, `Switch / PS4 (Limited 16:9)`, `Retro Upscaler (Pixel-Sharp)`, `PC Capture (Full RGB)`)
- **Lossless PNG Screenshots** (`~/Pictures/HD60Pro-*.png`) & **RTMP Live Streaming** (Twitch / YouTube)
- **Persistent Settings** (auto-saved to `~/.config/hd60-studio/settings.ini`)
- **Live Hardware Telemetry** (HDMI signal mode, downstream monitor EDID name & HDMI/DVI status, audio mixer & live clock drift ppm, encoder spawns)

## Prerequisites

- `mz0380` `v0.6.0-pro` kernel driver installed and loaded
- Rust toolchain (`cargo`)
- GStreamer (`gstreamer1.0-tools`, `gstreamer1.0-plugins-good`, `gstreamer1.0-plugins-ugly`, `gstreamer1.0-libav`, `gstreamer1.0-pulseaudio`), PipeWire (`pw-loopback`, `pactl`, `parec` or `pw-record`), and `ffmpeg` (for lossless single-file Flashback clip concat)

## Build & Run

```bash
cd tools/hd60-studio
cargo build --release --offline
./target/release/hd60-studio
```
