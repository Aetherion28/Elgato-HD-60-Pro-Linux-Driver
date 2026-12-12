// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 module parameters.
 *
 * The defaults are the validated capture configuration: `modprobe mz0380` with
 * no options is what every hardware run since M216 used. The ~130 reverse-
 * engineering knobs that used to live here were retired in M247; the values
 * they held are now constants at their single point of use, and git history
 * (and RE_FINDINGS.md) keeps what each of them was for.
 */

#include "mz0380.h"

bool mz0380_enable_video = true;
module_param_named(enable_video, mz0380_enable_video, bool, 0444);
MODULE_PARM_DESC(enable_video,
		 "register the V4L2 capture node (default 1). 0 brings the card up without a node, for a zero-spawn load/unload smoke test");

unsigned int mz0380_video_nodes = 4;
module_param_named(video_nodes, mz0380_video_nodes, uint, 0444);
MODULE_PARM_DESC(video_nodes,
		 "number of simultaneous V4L2 capture nodes backed by one hardware pipeline (1..4, default 4: 3 raw/main-H.264 + 1 H.264 substream)");

bool mz0380_enable_substream = true;
module_param_named(enable_substream, mz0380_enable_substream, bool, 0444);
MODULE_PARM_DESC(enable_substream,
		 "expose the last V4L2 node (when video_nodes >= 2) as the secondary hardware H.264 substream (op 0x05, default 1)");

bool mz0380_allow_fw_flash;
module_param_named(allow_fw_flash, mz0380_allow_fw_flash, bool, 0644);
MODULE_PARM_DESC(allow_fw_flash,
		 "SAFETY LOCK: must be set to 1 before writing to the sysfs fw_flash attribute to allow SPI flash firmware updates (default 0 = disabled)");

bool mz0380_allow_gv7601_spi;
module_param_named(allow_gv7601_spi, mz0380_allow_gv7601_spi, bool, 0644);
MODULE_PARM_DESC(allow_gv7601_spi,
		 "enable GV7601 SDI SPI register access (op 0x18/0x19) via sysfs for Yuan SDI boards (default 0; not physically present on Elgato HD60 Pro)");

bool mz0380_passthrough = true;
module_param_named(passthrough, mz0380_passthrough, bool, 0644);
MODULE_PARM_DESC(passthrough,
		 "drive the onboard IT66121 HDMI TX passthrough output (default 1)");

bool mz0380_tx_sync_emb;
module_param_named(tx_sync_emb, mz0380_tx_sync_emb, bool, 0644);
MODULE_PARM_DESC(tx_sync_emb,
		 "use IT66121 embedded BT.1120 sync timing table instead of external HS/VS/DE (default 0)");

bool mz0380_tx_out_rgb = true;
module_param_named(tx_out_rgb, mz0380_tx_out_rgb, bool, 0644);
MODULE_PARM_DESC(tx_out_rgb,
		 "convert YUV422 to RGB444 on IT66121 HDMI TX output as Windows does (default 1; 0 = YUV422)");

bool mz0380_allow_custom_modes = true;
module_param_named(allow_custom_modes, mz0380_allow_custom_modes, bool, 0644);
MODULE_PARM_DESC(allow_custom_modes,
		 "accept coherent non-CEA PC VESA and retro HDMI timings up to 1920x1200@60 instead of rejecting with -ERANGE (default 1)");

bool mz0380_raw_deliver = true;
module_param_named(raw_deliver, mz0380_raw_deliver, bool, 0444);
MODULE_PARM_DESC(raw_deliver,
		 "startup format: 1 = uncompressed YU12 (default), 0 = H.264. Applications choose freely with VIDIOC_S_FMT either way; this only decides what one that never asks gets");

bool mz0380_persistent_h264 = true;
module_param_named(persistent_h264, mz0380_persistent_h264, bool, 0444);
MODULE_PARM_DESC(persistent_h264,
		 "keep the card's encoder running between captures (default 1). Each restart spends one of the 8-18 encoder spawns the card survives per power cycle; leave this on");

bool mz0380_stream_without_signal = true;
module_param_named(stream_without_signal, mz0380_stream_without_signal, bool, 0644);
MODULE_PARM_DESC(stream_without_signal,
		 "let capture start with no HDMI source and show a NO SIGNAL picture until one appears (default 1). 0 makes STREAMON fail instead");

unsigned int mz0380_h264_frame_divisor;
module_param_named(h264_frame_divisor, mz0380_h264_frame_divisor, uint, 0444);
MODULE_PARM_DESC(h264_frame_divisor,
		 "H.264 frame schedule: 0 = every input frame (default), N >= 2 = one in N (2 halves 60 to 30 fps). 1 is invalid and treated as 2");

unsigned int mz0380_post_skip;
module_param_named(post_skip, mz0380_post_skip, uint, 0444);
MODULE_PARM_DESC(post_skip,
		 "raw capture decimation: deliver one in post_skip+1 source frames (default 0 = every frame). Lowers PCIe bandwidth on a slow slot");

bool mz0380_force_die_en;
module_param_named(force_die_en, mz0380_force_die_en, bool, 0644);
MODULE_PARM_DESC(force_die_en,
		 "force card hardware deinterlacer (die_en=1) even on progressive sources (default 0; progressive inputs skip the deinterlace frame buffer for lower latency)");

unsigned int mz0380_raw_early_poll_us = 250;
module_param_named(raw_early_poll_us, mz0380_raw_early_poll_us, uint, 0644);
MODULE_PARM_DESC(raw_early_poll_us,
		 "early raw DMA poll interval in microseconds (default 250 = 0.25 ms, 0 disables; active interval clamped to 100..5000 us)");

bool mz0380_raw_no_backlog = true;
module_param_named(raw_no_backlog, mz0380_raw_no_backlog, bool, 0644);
MODULE_PARM_DESC(raw_no_backlog,
		 "skip delivering a new raw frame to a V4L2 node that already has an unread frame queued in vb2 done_list (default 1 = zero V4L2 FIFO backlog)");

bool mz0380_raw_full_range;
module_param_named(raw_full_range, mz0380_raw_full_range, bool, 0644);
MODULE_PARM_DESC(raw_full_range,
		 "label raw formats as full-range (0-255) instead of limited (16-235, default). Changes only the colorimetry reported to applications");

unsigned long long mz0380_dma_iova_base = 0x100000000ULL;
module_param_named(dma_iova_base, mz0380_dma_iova_base, ullong, 0444);
MODULE_PARM_DESC(dma_iova_base,
		 "4 GiB-aligned IOVA where the DMA windows start (default 0x100000000). Change only if the driver reports the range is already mapped");

unsigned int mz0380_mode_follow = 4;
module_param_named(mode_follow, mz0380_mode_follow, uint, 0644);
MODULE_PARM_DESC(mode_follow,
		 "how many times per load the driver may restart the encoder by itself when the source comes back in another frame rate at the same size (default 4; each costs one encoder spawn). 0 = never: NO SIGNAL stays up until the application restarts the capture");

unsigned int mz0380_fault_inject;
module_param_named(fault_inject, mz0380_fault_inject, uint, 0644);
MODULE_PARM_DESC(fault_inject,
		 "TEST ONLY (default 0). 1 = map the H.264 and audio slots from fragmented pages as if the contiguous allocation had failed; 2 = as 1, and fail that mapping half-way to exercise its unwinding (streaming is then unavailable); 3 = STREAMON behaves as if PCI bus mastering were off. 1 and 2 are read at load");

/* On since M257 verified real content, byte order, rate and stereo. */
bool mz0380_enable_audio = true;
module_param_named(enable_audio, mz0380_enable_audio, bool, 0444);
MODULE_PARM_DESC(enable_audio,
		 "register an ALSA capture device for HDMI audio (default 1; 0 = video only)");

bool mz0380_audio_low_latency = true;
module_param_named(audio_low_latency, mz0380_audio_low_latency, bool, 0644);
MODULE_PARM_DESC(audio_low_latency,
		 "use card-side 10 ms low-latency audio DMA periods (120x4 @ 48 kHz, 64x4 @ 44.1 kHz, 80x4 @ 32 kHz; default 1, 0 = classic 256x4)");

/* SET_AIC_PARAMS (op 0x2a). Audio is the only user of the non-default values. */
bool mz0380_aic_every_frame;
module_param_named(aic_every_frame, mz0380_aic_every_frame, bool, 0644);
MODULE_PARM_DESC(aic_every_frame,
		 "send SET_AIC at every pipeline start, not only the first (default 0)");

unsigned int mz0380_aic_channels = 2;
module_param_named(aic_channels, mz0380_aic_channels, uint, 0644);
MODULE_PARM_DESC(aic_channels, "SET_AIC channel count (default 2)");

unsigned int mz0380_aic_bits = 16;
module_param_named(aic_bits, mz0380_aic_bits, uint, 0644);
MODULE_PARM_DESC(aic_bits, "SET_AIC sample width in bits (default 16)");

unsigned int mz0380_aic_freq = 48000;
module_param_named(aic_freq, mz0380_aic_freq, uint, 0644);
MODULE_PARM_DESC(aic_freq, "SET_AIC sample rate in Hz (default 48000)");

unsigned int mz0380_aic_period_frames = 256;
module_param_named(aic_period_frames, mz0380_aic_period_frames, uint, 0644);
MODULE_PARM_DESC(aic_period_frames,
		 "SET_AIC frames per period (default 256, the card's own default)");

unsigned int mz0380_aic_periods = 4;
module_param_named(aic_periods, mz0380_aic_periods, uint, 0644);
MODULE_PARM_DESC(aic_periods, "SET_AIC period count (default 4)");

unsigned int mz0380_aic_int_mode = 1;
module_param_named(aic_int_mode, mz0380_aic_int_mode, uint, 0644);
MODULE_PARM_DESC(aic_int_mode,
		 "SET_AIC interrupt mode: 1 = one EVENT bit per audio slot, as Windows sends (default)");
