# Elgato HD60 Pro Linux Driver (`mz0380`) + HD60 Studio

Full Linux driver (plus an optional lightweight app) for the **Elgato Game Capture HD60 Pro** PCIe card.

Once installed, the card just shows up like a normal capture device and audio input in **OBS**, **Discord**, **ffmpeg**, and browsers — with **0 ms HDMI passthrough** to your monitor and **lower capture delay than the official Windows driver**.

You don't need to extract any Windows firmware files. Everything works out of the box.

---

## Quick Install

Grab the files from the **[Releases page](https://github.com/Aetherion28/Elgato-HD-60-Pro-Linux-Driver/releases/latest)**:

### Ubuntu, Linux Mint, Debian, Pop!_OS
Download **`mz0380-dkms_0.7.2_all.deb`** and double-click it to install, or run:
```bash
sudo apt install ./mz0380-dkms_0.7.2_all.deb
```
*(Uninstall anytime with `sudo apt remove mz0380-dkms`.)*

### Fedora, Arch, openSUSE, and other distros
Make sure you have `dkms`, `make`, `gcc`, and your kernel headers installed, then download **`mz0380-hd60pro-driver-v0.7.2.run`** and run:
```bash
sudo bash mz0380-hd60pro-driver-v0.7.2.run
```
*(Uninstall anytime with `sudo bash mz0380-hd60pro-driver-v0.7.2.run --uninstall`.)*

### Optional Companion App (`hd60-studio`)
If you want a simple app like Elgato's Windows software (with live preview, recording, RAM flashback replay, audio monitoring, picture controls that save across reboots, and a built-in 1-click driver installer & updater), download **`hd60-studio`** from Releases and run it:
```bash
chmod +x hd60-studio
./hd60-studio
```
*(You can even just download `hd60-studio` first and click **Install Driver** inside the app — it automatically grabs the right `.deb` or `.run` package for your distro and notifies you when a newer driver release comes out.)*

---

## Quick OBS Setup

1. Add a **Video Capture Device (V4L2)** source and pick **HD60 Pro HDMI capture**.
2. Set Video Format to **YU12** or **NV12**, and **uncheck "Use Buffering"** so there's no added delay.
3. Add an **Audio Input Capture** source and pick **HD60 Pro HDMI** (it's a separate audio device, just like on Windows).

> **Tip:** Right-clicking your OBS preview and opening a **Fullscreen Projector** bypasses desktop VSync compositing and gets you down to ~33 ms end-to-end delay.

---

## What It Can Do (Including Stuff Windows Can't)

- **~33 ms capture delay** (about half of Windows Instant Gameview's ~55-70 ms), with **10 ms hardware HDMI audio** and untouched **0 ms HDMI passthrough** to your monitor.
- **Open it in multiple apps at once** — creates 4 capture devices (`/dev/video0` to `/dev/video3`) backed by the same card, so you can run OBS, Discord, an autosplitter, and hardware recording at the same time with zero "Device in Use" errors.
- **Unlocked 60 Mbps hardware H.264 encoder** — main H.264 stream + a dedicated secondary H.264 substream on `/dev/video3`, with live bitrate, GOP, profile (Baseline/Main/High), CBR/VBR, Min/Max QP, CABAC/CAVLC, Force IDR, and in-silicon scaling/cropping at ~0% CPU.
- **Retro consoles & PC resolutions** — handles standard 480i/480p/576p/720p/1080i/1080p, plus retro **240p / 288p** (OSSC, RetroTINK, MiSTer) and **PC monitor resolutions** from 800x600 up to 1920x1200@60.
- **Live picture, color, and passthrough controls** — adjust Brightness, Contrast, Saturation, Hue, RGB Range (Limited/Full), BT.601/BT.709, Input CSC, Nearest (pixel-sharp) or Bilinear scaling, 4:3/16:9 aspect ratio lock, overscan crop, H/V flip, deinterlacing mode, No-Signal screen (Banner / Black / Color Bars), and toggle HDMI passthrough video/audio/color live without restarting your capture.
- **Multi-channel HDMI audio** — 2, 4, 6, or 8 channel LPCM at 32 / 44.1 / 48 kHz with native volume/mute mixer controls.
- **Sleep / resume support** — properly powers down and wakes back up across S3 sleep.
- **Optional Rust app (`hd60-studio`)** — low-latency preview, 0%-CPU hardware H.264 recording, **RAM-only Flashback Replay Buffer** (saves clips without wearing out your SSD), dual-track Game + Mic MKV recording, live VU meter, audio monitor device selector, 1-click Bluetooth audio delay sync, and console presets.

---

## Supported Cards

Only the internal PCIe **Elgato Game Capture HD60 Pro** (`12ab:0380` / `12ab:0381`) is supported:

| PCI Subsystem | Card |
|---|---|
| `1cfa:0003` | HD60 Pro Rev. 1 |
| `1cfa:0005` | HD60 Pro Rev. 2 |
| `1cfa:0006` | HD60 Pro Rev. 1 (Ryzen fix) |
| `1cfa:0010` | HD60 Pro Rev. 3 (`12ab:0381`) |
| `12ab:05cf` | HD60 Pro prototype |

You can check yours with `lspci -nn -d 12ab:`.
*(The USB HD60 S / HD60 X and the 4K60 Pro are completely different hardware and aren't supported here.)*

---

## Common Issues & Fixes

- **Card shows up, but won't stream (`no IOMMU domain`)**: Make sure **VT-d** (Intel) or **AMD-Vi / IOMMU** (AMD) is turned on in your BIOS. On some Intel systems you also need `intel_iommu=on` in your kernel boot options (and don't use `iommu=off`). If you use `iommu=pt` for VFIO/VMs, see [Keeping `iommu=pt`](#keeping-iommupt) below.
- **Secure Boot is enabled (`Key was rejected by service`)**: Both the `.deb` and `.run` installers automatically detect Secure Boot and walk you through a quick, free one-time MOK key setup — just pick a temporary password when prompted, reboot, and choose **Enroll MOK** on the blue screen once. After that, the driver signs itself automatically on every kernel update.
- **Wrong colors (green or magenta tint) after switching consoles/modes**: Toggle the Input CSC / RGB Range control in V4L2 or `hd60-studio`, or run `echo csc | sudo tee /proc/mz0380-hdmi`.
- **Stuck on NO SIGNAL even though a console is on**: Make sure the console isn't outputting HDCP-encrypted content (for example, turn off HDCP in PlayStation system settings — just like on Windows). If a camera dropped HDMI handshake on boot, `echo hpd 1 | sudo tee /proc/mz0380-hdmi` sends a quick hot-plug pulse.

---

<details>
<summary><strong>Advanced / Technical Reference (Build from source, NixOS, module options, sysfs, diagnostics)</strong></summary>

### Building from source

Requires kernel headers (`/lib/modules/$(uname -r)/build`), `dkms` (recommended), and the compiler your kernel was built with (`gcc` or `clang`/`lld`).

```bash
make
sudo make dkms-install
sudo modprobe mz0380
```

DKMS automatically rebuilds the driver whenever your kernel updates. Without DKMS, use `sudo make install` (current kernel only). Remove with `sudo make dkms-uninstall` or `sudo make uninstall`.

To build `hd60-studio` from source (requires Rust/Cargo):
```bash
cd tools/hd60-studio
cargo build --release
./target/release/hd60-studio
```

### NixOS

Use the included flake in your `flake.nix`:

```nix
{
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  inputs.mz0380.url = "github:Aetherion28/Elgato-HD-60-Pro-Linux-Driver";
  inputs.mz0380.inputs.nixpkgs.follows = "nixpkgs";

  outputs = { nixpkgs, mz0380, ... }: {
    nixosConfigurations.myhost = nixpkgs.lib.nixosSystem {
      modules = [
        ./configuration.nix
        mz0380.nixosModules.default
        { hardware.mz0380.enable = true; }
      ];
    };
  };
}
```

Module options can be passed through `hardware.mz0380.moduleOptions = { ... };`. Without flakes, call `nix/package.nix` in `boot.extraModulePackages`.

### Keeping `iommu=pt`

If you need `iommu=pt` for VM passthrough, you can switch just the HD60 Pro's IOMMU group to translated DMA while unbound (the card must be in its own IOMMU group):

```bash
lspci -D -d 12ab:
sudo modprobe -r mz0380
sudo scripts/mz0380-prepare-iommu.sh 0000:06:00.0
sudo modprobe mz0380
```

### Video formats & CLI examples

| Format | Notes |
|---|---|
| `YU12` | Native 4:2:0 planar from card (default) |
| `NV12` | Semi-planar 4:2:0 (great for OBS / GPU encoders) |
| `YV12` | Planar 4:2:0 (V/U swapped) |
| `YUYV` | Packed 4:2:2 (browsers, Discord, older V4L2 apps) |
| `H264` | Card's onboard hardware H.264 encoder (up to 60 Mbps; main + `/dev/video3` substream) |

```bash
# Find the capture device
NODE=$(grep -l 'HD60 Pro HDMI capture' /sys/class/video4linux/video*/name | head -n1 | sed 's|/sys/class/video4linux/|/dev/|; s|/name||')

# Watch live with ffplay
ffplay -f v4l2 -input_format yuv420p "$NODE"

# Record card's hardware H.264 directly (no re-encoding)
ffmpeg -f v4l2 -input_format h264 -i "$NODE" -c copy out.mkv

# Check live status (safe while streaming)
cat /proc/mz0380-state
```

### Module parameters

None are required by default. You can set overrides in `/etc/modprobe.d/mz0380.conf`:

| Parameter | Default | Description |
|---|---|---|
| `video_nodes` | `4` | Simultaneous V4L2 nodes (`1..4`: 3 raw/main-H.264 + 1 H.264 substream) |
| `enable_substream` | `1` | Expose the last node (`/dev/video3`) as the secondary hardware H.264 substream |
| `raw_early_poll_us` | `250` | Early raw DMA poll interval in microseconds (`0` disables; active `100..5000`) |
| `raw_no_backlog` | `1` | Drop unread stale raw frames to prevent V4L2 FIFO latency buildup |
| `force_die_en` | `0` | Force card hardware deinterlacer on progressive inputs (`0` = lower latency) |
| `audio_low_latency` | `1` | 10 ms hardware audio DMA (`120x4` @ 48 kHz, `64x4` @ 44.1 kHz, `80x4` @ 32 kHz); `0` = `256x4` |
| `enable_audio` | `1` | Register the ALSA HDMI audio capture device (`0` = video only) |
| `passthrough` | `1` | Drive onboard IT66121 HDMI TX passthrough |
| `allow_custom_modes` | `1` | Accept coherent non-CEA PC VESA and retro HDMI timings up to 1920x1200@60 |
| `persistent_h264` | `1` | Keep card encoder running between captures for instant re-attach |
| `stream_without_signal` | `1` | Output a NO SIGNAL picture when no HDMI input is connected |
| `mode_follow` | `4` | Automatic encoder restarts per load on source frame-rate changes |
| `raw_deliver` | `1` | Startup format for apps that never request one (`1` = YU12, `0` = H.264) |
| `raw_full_range` | `0` | Label raw formats as full-range (0-255) |
| `h264_frame_divisor` | `0` | H.264 frame decimation (`0` = every frame, `2` = half rate) |
| `post_skip` | `0` | Raw capture decimation (deliver 1 in `post_skip + 1` frames) |
| `dma_iova_base` | `0x100000000` | 4 GiB-aligned base IOVA for card DMA windows |
| `allow_fw_flash` | `0` | **Safety lock**: must be `1` to unlock SPI flash writes via sysfs `fw_flash` |
| `allow_gv7601_spi` | `0` | **Safety lock**: enable GV7601 SDI SPI sysfs access on Yuan SDI boards |

### Hardware OSD, firmware flasher & PCI sysfs attributes

Root-only hardware extension attributes live under `/sys/bus/pci/devices/<bdf>/`:

| Attribute | Mode | Usage |
|---|---|---|
| `osd_text` | WO | `<line 0..23> <color 0..2> <font> <x> <y> [text <=64B]` (op `0x50`) |
| `osd_bar` | WO | `<line 0..1> <show 0|1> <x> <y> <w> <h> <Y> <U> <V>` (op `0x51`) |
| `osd_logo` | WO (bin) | Upload custom logo (`0x55aa55aa` magic + `w` + `h` + payload, max 320x240 / 256 KiB; ops `0x60`/`0x61`) |
| `osd_logo_pos` | WO | `<show 0|1> <reload 0|1> <pic_order> <x> <y>` (op `0x62`) |
| `video_invisible` | WO | `0` or `1` — hide/show video layer (op `0x52`) |
| `pic_enc` | RW | 16-byte `PIC_ENC` read/write (op `0x6e`) |
| `fw_flash` | WO | `dryrun <file>`, `app <file>` (`0x0b`/`0x0c`), or `base <0|1|2> <file>` (`0x0e`/`0x0f`). Non-dry-run requires `allow_fw_flash=1` and a cold power-off afterwards |
| `gpio` | RW | Read pins or write `init`, `set <pin> <0|1>`, `dir <pin> <in|out>` (`0x14`/`0x15`/`0x17`) |
| `i2c_combo` | WO | `r <dev8_hex> <len 1..32>` or `w <dev8_hex> <hex_bytes>` (`0x20`) |
| `gv7601_spi` | RW | Yuan SDI boards only (`allow_gv7601_spi=1`): `r <reg_hex>` / `w <reg_hex> <val_hex>` (`0x18`/`0x19`) |

### Diagnostics & source layout

- `/proc/mz0380` — card identity, firmware version, video nodes, passthrough summary
- `/proc/mz0380-state` — live frame/audio/latency/drift/encoder counters (free to read while streaming)
- `/proc/mz0380-hdmi` — receiver diagnostics (`watch`, `csc`, `hpd`, `edid`)
- `dyndbg` — `insmod mz0380.ko dyndbg='format ^mbx +p'` traces every mailbox command

```text
src/mz0380-pci.c          PCI probe/remove, S3 suspend/resume
src/mz0380-cards.c        board table & bring-up
src/mz0380-mailbox.c      BAR0/BAR5 command mailbox
src/mz0380-fw.c           on-card ARM firmware handshake
src/mz0380-mst3367*.c     MST3367 HDMI receiver & timing detection
src/mz0380-it66121.c      IT66121 HDMI TX passthrough
src/mz0380-signal.c       signal state, mode following & DV timings
src/mz0380-video.c        V4L2 nodes (raw, main H.264, substream) & controls
src/mz0380-vb2.c          streaming lifecycle & persistent pipeline
src/mz0380-dma.c          DMA rings (raw, main/sub H.264, audio) & IRQ
src/mz0380-dma-stream.c   encoder start/stop, live SET_ENC (0x2d), SET_AIC (0x2a)
src/mz0380-dma-drain.c    main/sub H.264 & raw frame delivery
src/mz0380-dma-raw.c      raw frame copy, scaling, crop, ProcAmp & flip
src/mz0380-no-signal.c    NO SIGNAL picture generator
src/mz0380-audio.c        ALSA capture (2/4/6/8-ch, 32/44.1/48 kHz, mixer)
src/mz0380-osd.c          card-side hardware OSD/logo/bar & PCI sysfs hub
src/mz0380-fw-flash.c     safety-gated SPI firmware flasher
src/mz0380-hw-ext.c       GPIO, I2C combo & Yuan GV7601 SPI
src/mz0380-proc.c         /proc status files
tools/hd60-studio/        optional pure-Rust companion app
```

</details>

---

## License & Credits

Licensed under **GPL-2.0-or-later** (see `COPYING`).

- Built on top of the open-source **`Wolffyx/hd60pro-linux-driver`** (GPL-2.0-or-later, Marius Gabriel Lupu & contributors), which laid the groundwork for the MZ0380 mailbox, IOMMU DMA rings, and `RE_FINDINGS.md` reverse-engineering notes.
- `src/mz0380-mst3367.c` follows the MST3367 init structure from **`hdcapm`** (Steven Toth / Michael Grzeschik, GPL-2), independently verified against `e60MZ0380.X64.SYS`. No code derives from `sc0710`.

*This project was written with assistance from Gemini 4 Neon.*
