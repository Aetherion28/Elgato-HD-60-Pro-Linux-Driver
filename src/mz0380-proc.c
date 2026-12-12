// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 procfs: device list, capture state, and the HDMI receiver commands.
 *
 *   /proc/mz0380        (0444) cards, PCI identity and video node
 *   /proc/mz0380-state  (0444) pipeline, signal and delivery counters. Reading
 *                              it costs no card traffic, so it is safe to poll
 *                              while capturing (scripts/mz0380-m230-*.sh do).
 *   /proc/mz0380-hdmi   (0600) receiver commands; reading it shows the usage.
 */

#include <linux/math64.h>
#include <linux/uaccess.h>

#include "mz0380.h"

#define MZ0380_PROC_CMD_MAX	64

static const char *mz0380_name_or(const char * const *table, size_t count,
				  u8 idx)
{
	return idx < count ? table[idx] : "unknown";
}

static int mz0380_proc_show(struct seq_file *m, void *v)
{
	struct mz0380_dev *dev;

	mutex_lock(&mz0380_devlist_lock);
	list_for_each_entry(dev, &mz0380_devlist, devlist) {
		seq_printf(m, "%s\n", dev->name);
		seq_printf(m, "  device     : %s\n", pci_name(dev->pci));
		seq_printf(m, "  pci id     : %04x:%04x\n",
			   dev->pci->vendor, dev->pci->device);
		seq_printf(m, "  subsystem  : %04x:%04x\n",
			   dev->pci->subsystem_vendor,
			   dev->pci->subsystem_device);
		seq_printf(m, "  board      : %s\n",
			   mz0380_boards[dev->board].name);
		seq_printf(m, "  firmware   : %u.%u (the card's own flash; the host never uploads)\n",
			   dev->fw_version_major, dev->fw_version_minor);
		if (dev->video_registered && dev->nr_nodes) {
			unsigned int i;

			seq_puts(m, "  video nodes:");
			for (i = 0; i < dev->nr_nodes; i++)
				if (dev->nodes[i].registered)
					seq_printf(m, " /dev/%s",
						   video_device_node_name(&dev->nodes[i].vdev));
			seq_putc(m, '\n');
		} else {
			seq_puts(m, "  video nodes: none\n");
		}
		seq_printf(m, "  passthrough: %s (sink='%s' %s, VIC %u, audio=%uHz, muted=%u)\n",
			   dev->it66121_present ? "IT66121 HDMI TX" : "none",
			   dev->tx_monitor_name[0] ? dev->tx_monitor_name : "unprobed",
			   dev->tx_sink_hdmi ? "HDMI" : "DVI",
			   dev->it66121_vic, dev->mst_audio_freq ?: 48000,
			   dev->it66121_muted);
	}
	mutex_unlock(&mz0380_devlist_lock);
	return 0;
}

/*
 * M255: how the contiguous-or-fragmented slots ended up mapped, and how often
 * a capture start was refused because bus mastering was off. A fix nobody can
 * see taking effect is not verified.
 */
static void mz0380_dma_blocks_show(struct seq_file *m, struct mz0380_dev *dev)
{
	unsigned int hc, hf, sc = 0, sf = 0, ac, af;

	mz0380_dma_blocks_count(dev->h264_bufs, ARRAY_SIZE(dev->h264_bufs),
				&hc, &hf);
	mz0380_dma_blocks_count(dev->audio_bufs, ARRAY_SIZE(dev->audio_bufs),
				&ac, &af);
	if (dev->sub_capable) {
		mz0380_dma_blocks_count(dev->h264_sub_bufs,
					ARRAY_SIZE(dev->h264_sub_bufs),
					&sc, &sf);
		seq_printf(m, "  dma slots  : H.264 %u contiguous + %u fragmented, sub %u+%u, audio %u + %u; %u capture start(s) refused with bus mastering off; fault_inject=%u\n",
			   hc, hf, sc, sf, ac, af, dev->busmaster_refusals,
			   mz0380_fault_inject);
	} else {
		seq_printf(m, "  dma slots  : H.264 %u contiguous + %u fragmented, audio %u + %u; %u capture start(s) refused with bus mastering off; fault_inject=%u\n",
			   hc, hf, ac, af, dev->busmaster_refusals,
			   mz0380_fault_inject);
	}
}

static void mz0380_state_pipeline(struct seq_file *m, struct mz0380_dev *dev)
{
	u32 fourcc = mz0380_current_pixelformat(dev);

	seq_printf(m, "  pixelformat: %4.4s\n", (char *)&fourcc);
	seq_printf(m, "  frame size : %ux%u\n",
		   dev->capture.width, dev->capture.height);
	if (dev->capture.source_width && dev->capture.source_height)
		seq_printf(m, "  source     : %ux%u%c @ %u fps\n",
			   dev->capture.source_width,
			   dev->capture.source_height,
			   dev->capture.source_interlaced ? 'i' : 'p',
			   dev->capture.source_fps);
	else
		seq_puts(m, "  source     : unlocked\n");
	/*
	 * M169: the number that decides whether the next hardware run is safe.
	 * Per load - scripts/mz0380-spawns.sh accumulates it per power cycle.
	 */
	seq_printf(m, "  enc spawns : %u since insmod (card wedges somewhere in 8-18 per POWER CYCLE)\n",
		   dev->encoder_spawns);
	seq_printf(m, "  pipeline   : %s, VB2 %s (%d active), %u attachment(s), %u cached SPS/PPS bytes%s%s\n",
		   READ_ONCE(dev->pipeline_running) ? "running" : "stopped",
		   mz0380_any_streaming(dev) ? "attached" : "detached",
		   atomic_read(&dev->active_streams),
		   dev->pipeline_attach_count, dev->h264_parameter_sets_len,
		   READ_ONCE(dev->pipeline_reconfigure_pending) ||
		   (READ_ONCE(dev->pipeline_running) &&
		    mz0380_pipeline_config_stale(dev)) ?
		   ", replacement pending" : "",
		   READ_ONCE(dev->pipeline_start_failed) ?
		   ", deferred start failed" : "");
	{
		static const char * const prof_names[] = {
			"baseline", "main", "high"
		};

		seq_printf(m, "  encoder    : bitrate=%u gop=%u profile=%s rc=%s qp=%u..%u entropy=%s scale=%ux%u, H.264 frame divisor %u\n",
			   dev->capture.enc_bitrate, dev->capture.enc_gop,
			   mz0380_name_or(prof_names, ARRAY_SIZE(prof_names),
					  READ_ONCE(dev->capture.enc_profile)),
			   READ_ONCE(dev->capture.enc_rc_mode) ? "CBR" : "VBR",
			   READ_ONCE(dev->capture.enc_qp_min),
			   READ_ONCE(dev->capture.enc_qp_max),
			   READ_ONCE(dev->capture.enc_entropy) ? "CABAC" : "CAVLC",
			   READ_ONCE(dev->capture.enc_out_width),
			   READ_ONCE(dev->capture.enc_out_height),
			   mz0380_h264_frame_divisor);
	}
	seq_printf(m, "  irq        : %d total, %d frame events, %llu dropped before drain\n",
		   atomic_read(&dev->irq_count),
		   atomic_read(&dev->irq_video_count),
		   (unsigned long long)READ_ONCE(dev->frame_event_drops));
	mz0380_dma_blocks_show(m, dev);
}

static void mz0380_state_delivery(struct seq_file *m, struct mz0380_dev *dev)
{
	seq_printf(m, "  h264 frames: %llu delivered, %llu dropped, %llu suppressed behind placeholder, %llu discarded while detached (pipeline lifetime)\n",
		   (unsigned long long)dev->h264_frames_delivered,
		   (unsigned long long)dev->h264_frames_dropped,
		   (unsigned long long)dev->h264_frames_suppressed,
		   (unsigned long long)dev->h264_frames_discarded);
	seq_printf(m, "  substream  : %s, bitrate=%u gop=%u scale=%ux%u, %llu delivered, %llu dropped\n",
		   !dev->sub_capable ? "disabled" :
		   READ_ONCE(dev->pipeline_substream) ? "active" : "idle",
		   dev->capture.sub_bitrate, dev->capture.sub_gop,
		   READ_ONCE(dev->capture.sub_out_width),
		   READ_ONCE(dev->capture.sub_out_height),
		   (unsigned long long)dev->h264_sub_frames_delivered,
		   (unsigned long long)dev->h264_sub_frames_dropped);
	if (!dev->deliver_raw && !READ_ONCE(dev->pipeline_raw))
		return;
	seq_printf(m, "  raw frames : %llu delivered, %llu dropped, %llu stub completions skipped (post_skip=%u, %zu bytes per frame)\n",
		   (unsigned long long)dev->raw_frames_delivered,
		   (unsigned long long)dev->raw_frames_dropped,
		   (unsigned long long)dev->raw_stub_completions,
		   mz0380_post_skip, mz0380_raw_frame_bytes(dev));
	{
		u64 early = READ_ONCE(dev->raw_early_deliveries);
		u64 irq = READ_ONCE(dev->raw_irq_deliveries);
		u64 samples = READ_ONCE(dev->raw_early_lead_samples);
		u64 sum_ns = READ_ONCE(dev->raw_early_lead_ns_sum);
		u64 backlog_skips = READ_ONCE(dev->raw_backlog_skips);
		u64 avg_tenths = samples ?
			div_u64(div64_u64(sum_ns, samples) + 50000ULL,
				100000ULL) : 0;
		u32 lead_rem = 0;
		u64 lead_ms = div_u64_rem(avg_tenths, 10, &lead_rem);

		seq_printf(m, "  early_raw  : %llu early / %llu irq, avg lead %llu.%u ms (%llu samples, poll=%u us, no_backlog=%u skips=%llu)\n",
			   (unsigned long long)early,
			   (unsigned long long)irq,
			   (unsigned long long)lead_ms, lead_rem,
			   (unsigned long long)samples,
			   READ_ONCE(mz0380_raw_early_poll_us),
			   READ_ONCE(mz0380_raw_no_backlog) ? 1u : 0u,
			   (unsigned long long)backlog_skips);
	}
	seq_printf(m, "  raw fills  : %llu slots skipped with luma still clear (M229), %llu with luma done but CHROMA still clear (M238), chroma test ran %llu times, best %u/%u samples at the clear value (M244), %llu colourless frames passed on a second look (M247)\n",
		   (unsigned long long)dev->raw_incomplete_tail,
		   (unsigned long long)dev->raw_incomplete_chroma,
		   (unsigned long long)dev->raw_chroma_probes,
		   dev->raw_chroma_max_clear, MZ0380_RAW_FILL_SAMPLES,
		   (unsigned long long)dev->raw_chroma_neutral);
	seq_printf(m, "  raw repeats: %llu identical-head observations, %llu torn frames discarded mid-copy, %llu completions with >1 slot ready (M222/M223)\n",
		   (unsigned long long)dev->raw_dup_content,
		   (unsigned long long)dev->raw_frames_torn,
		   (unsigned long long)dev->raw_multi_landed);
	seq_printf(m, "  raw rhythm : spacing in frame periods <.25/.5/1/1.5/2/>2.25 - card events %u/%u/%u/%u/%u/%u, frames taken %u/%u/%u/%u/%u/%u; slots ready per scan 0-4 %u/%u/%u/%u/%u; events per drain 1/2/3+ %u/%u/%u (M251)\n",
		   dev->cadence_event[0], dev->cadence_event[1],
		   dev->cadence_event[2], dev->cadence_event[3],
		   dev->cadence_event[4], dev->cadence_event[5],
		   dev->cadence_take[0], dev->cadence_take[1],
		   dev->cadence_take[2], dev->cadence_take[3],
		   dev->cadence_take[4], dev->cadence_take[5],
		   dev->cadence_ready[0], dev->cadence_ready[1],
		   dev->cadence_ready[2], dev->cadence_ready[3],
		   dev->cadence_ready[4], dev->cadence_batch[0],
		   dev->cadence_batch[1], dev->cadence_batch[2]);
}

/* M246: the audio window + native mixer & live drift rate. */
static void mz0380_state_audio(struct seq_file *m, struct mz0380_dev *dev)
{
	u64 first_ns, last_ns, dur_ns, abytes, alsa_bytes, rate_bytes;
	unsigned int ch, bpf, nom_hz, ll;
	u32 chunk_bytes;
	u64 meas_hz = 0;
	s64 drift_ppm = 0;
	bool drift_valid = false;

	if (!dev->audio_capable)
		return;

	first_ns = READ_ONCE(dev->audio_first_ns);
	last_ns = READ_ONCE(dev->audio_last_ns);
	abytes = READ_ONCE(dev->audio_bytes);
	alsa_bytes = READ_ONCE(dev->audio_alsa_bytes);
	dur_ns = (last_ns > first_ns) ? (last_ns - first_ns) : 0;
	ch = READ_ONCE(dev->audio_channels) ?:
	     READ_ONCE(dev->pipeline_audio_channels) ?:
	     mz0380_aic_channels ?: 2u;
	bpf = ch * 2u;
	nom_hz = READ_ONCE(dev->pipeline_audio_rate) ?:
		 mz0380_audio_effective_rate(dev);
	chunk_bytes = READ_ONCE(dev->pipeline_audio_chunk_bytes) ?:
		      mz0380_audio_chunk_bytes(dev);
	ll = (READ_ONCE(mz0380_aic_period_frames) == 256u &&
	      READ_ONCE(mz0380_audio_low_latency)) ? 1u : 0u;

	if (alsa_bytes > 0)
		rate_bytes = alsa_bytes;
	else if (ch <= 2u)
		rate_bytes = abytes;
	else
		rate_bytes = 0;

	if (dur_ns >= 100000000ULL && bpf > 0 && rate_bytes > 0 && nom_hz > 0) {
		u64 frames = div_u64(rate_bytes, bpf);
		u64 dur_us = div_u64(dur_ns, NSEC_PER_USEC);

		while (frames > (U64_MAX / 1000000000ULL)) {
			frames >>= 1;
			dur_us >>= 1;
		}
		if (dur_us > 0) {
			u64 meas_mhz = div64_u64(frames * 1000000000ULL, dur_us);
			s64 diff_mhz = (s64)meas_mhz - (s64)nom_hz * 1000LL;

			meas_hz = div_u64(meas_mhz + 500ULL, 1000ULL);
			drift_ppm = div64_s64(diff_mhz * 1000LL, (s64)nom_hz);
			drift_valid = true;
		}
	}

	seq_printf(m, "  audio      : %llu events, %llu slots, %llu bytes, %llu empty, %llu overrun, %llu bad token, %llu fifo drops, max extent %u, slots seen 0x%x, last event %08x token %08x (M246)\n",
		   (unsigned long long)dev->audio_events,
		   (unsigned long long)dev->audio_slots,
		   (unsigned long long)abytes,
		   (unsigned long long)dev->audio_empty,
		   (unsigned long long)dev->audio_overrun,
		   (unsigned long long)dev->audio_bad_token,
		   (unsigned long long)dev->audio_fifo_drops,
		   dev->audio_max_extent, dev->audio_slots_seen,
		   dev->audio_last_event, dev->audio_last_token);
	seq_printf(m, "  audio alsa : %llu bytes delivered, %llu hw periods, %llu silence periods, %llu pushes refused (why 0x%x); audio for %llu ms (M246)\n",
		   (unsigned long long)alsa_bytes,
		   (unsigned long long)dev->audio_alsa_periods,
		   (unsigned long long)dev->audio_alsa_silence_periods,
		   (unsigned long long)dev->audio_alsa_bails,
		   dev->audio_alsa_bail_why,
		   (unsigned long long)div_u64(dur_ns, NSEC_PER_MSEC));
	if (drift_valid)
		seq_printf(m, "  audio mixer: mute=%s volume=%u%% ch=%u rate=%lluHz rate_nom=%uHz ll=%u (%uB) (drift %+lld ppm)\n",
			   READ_ONCE(dev->audio_mute) ? "on" : "off",
			   READ_ONCE(dev->audio_volume), ch,
			   (unsigned long long)meas_hz, nom_hz, ll, chunk_bytes,
			   (long long)drift_ppm);
	else
		seq_printf(m, "  audio mixer: mute=%s volume=%u%% ch=%u rate=n/a rate_nom=%uHz ll=%u (%uB)\n",
			   READ_ONCE(dev->audio_mute) ? "on" : "off",
			   READ_ONCE(dev->audio_volume), ch, nom_hz, ll,
			   chunk_bytes);
	seq_printf(m, "  audio pcm  : %u opens, %u prepares, %u starts, %u stops, %u closes; refused %llu while closed, %llu while open but not started (M246)\n",
		   dev->audio_alsa_opens, dev->audio_alsa_prepares,
		   dev->audio_alsa_starts, dev->audio_alsa_stops,
		   dev->audio_alsa_closes,
		   (unsigned long long)dev->audio_alsa_bail_closed,
		   (unsigned long long)dev->audio_alsa_bail_idle);
}

static void mz0380_state_receiver(struct seq_file *m, struct mz0380_dev *dev)
{
	static const char * const cs_names[] = {
		"RGB", "YUV422", "YUV444", "undefined"
	};
	/* M252: AVI InfoFrame Q1:Q0 - what the source says its RGB range is */
	static const char * const q_names[] = {
		"default", "limited", "full", "reserved"
	};
	unsigned long last = READ_ONCE(dev->last_h264_frame_stamp);

	if (dev->mst_b2_48_valid)
		seq_printf(m, "  colourspace: source %s, RGB range %s (0x48=%02x 0x4a=%02x cached)",
			   cs_names[(dev->mst_b2_48 & 0x60) >> 5],
			   q_names[(dev->mst_b2_4a >> 2) & 3],
			   dev->mst_b2_48, dev->mst_b2_4a);
	else
		seq_puts(m, "  colourspace: not yet read");
	if (dev->mst_csc_applied_valid)
		seq_printf(m, ", CSC 0x92=%02x (%s)\n", dev->mst_csc_applied,
			   dev->mst_csc_applied ?
			   (dev->mst_csc_table ?: "hdcapm RGB matrix") :
			   "bypass");
	else
		seq_puts(m, ", CSC never written\n");
	seq_printf(m, "  rearms     : %llu MST3367 AUTO_POSITION re-arms (only on real lock loss since M233)\n",
		   (unsigned long long)dev->mst_rearms);
	/* M256: the count that says a mode change was followed, and what is left. */
	seq_printf(m, "  mode follow: %u of %u automatic encoder restart(s) used after a source mode change%s; silent_restarts=%u/%u\n",
		   dev->mode_follow_restarts, mz0380_mode_follow,
		   dev->follow_timing ? "; a new mode is being timed now" : "",
		   dev->silent_restarts, MZ0380_MAX_SILENT_RESTARTS);
	seq_printf(m, "  placeholder: %s, %llu NO SIGNAL IDRs delivered, %llu cadence misses, %llu raw NO SIGNAL frames delivered\n",
		   READ_ONCE(dev->no_signal_active) ?
		   "SHOWING (no usable source)" : "not shown (source is live)",
		   (unsigned long long)dev->no_signal_frames_delivered,
		   (unsigned long long)dev->no_signal_frames_missed,
		   (unsigned long long)dev->no_signal_raw_frames);
	if (last)
		seq_printf(m, "  recovery  : %s, last card frame %ums ago\n",
			   READ_ONCE(dev->signal_recovering) ? "active" : "idle",
			   jiffies_to_msecs(jiffies - last));
}

static int mz0380_proc_state_show(struct seq_file *m, void *v)
{
	static const char * const tx_color_names[] = {
		"auto", "RGB", "YUV422"
	};
	static const char * const rgb_range_names[] = {
		"auto", "limited", "full"
	};
	static const char * const cmatrix_names[] = {
		"auto", "bt601", "bt709"
	};
	static const char * const icsc_names[] = {
		"auto", "force-rgb", "force-yuv"
	};
	static const char * const scale_names[] = {
		"nearest", "bilinear"
	};
	static const char * const aspect_names[] = {
		"stretch", "keep", "4:3", "16:9"
	};
	static const char * const deint_names[] = {
		"card-hw", "raw", "host-blend"
	};
	static const char * const nosig_names[] = {
		"banner", "black", "colorbars"
	};
	struct mz0380_dev *dev;

	mutex_lock(&mz0380_devlist_lock);
	list_for_each_entry(dev, &mz0380_devlist, devlist) {
		seq_printf(m, "%s\n", dev->name);
		seq_printf(m, "  card       : handshake %s, firmware %u.%u, streaming %s\n",
			   mz0380_fw_state_name(dev->fw_state),
			   dev->fw_version_major, dev->fw_version_minor,
			   dev->dma_armed ? "available" : "UNAVAILABLE");
		if (dev->video_registered && dev->nr_nodes) {
			unsigned int i;

			for (i = 0; i < dev->nr_nodes; i++) {
				struct mz0380_node *n = &dev->nodes[i];
				u32 nf = mz0380_node_pixelformat(n);

				if (!n->registered)
					continue;
				seq_printf(m, "  node[%u]    : /dev/%s %ux%u %4.4s (%s)%s\n",
					   i, video_device_node_name(&n->vdev),
					   n->width, n->height, (char *)&nf,
					   READ_ONCE(n->streaming) ? "streaming" : "idle",
					   n->is_substream ? " (H.264 substream)" : "");
			}
		}
		seq_printf(m, "  passthrough: %s id=%02x%02x%02x sink='%s'(%s,%uB) vic=%u audio=%uHz tx_video=%s tx_audio=%s tx_color=%s muted=%u mode_sets=%u sync=%s out=%s\n",
			   dev->it66121_present ? "IT66121" : "none",
			   dev->it66121_chip_id[0], dev->it66121_chip_id[1],
			   dev->it66121_chip_id[2],
			   dev->tx_monitor_name[0] ? dev->tx_monitor_name : "unprobed",
			   dev->tx_sink_hdmi ? "HDMI" : "DVI",
			   dev->tx_edid_len, dev->it66121_vic,
			   dev->mst_audio_freq ?: 48000,
			   READ_ONCE(dev->tx_video_enable) ? "on" : "off",
			   READ_ONCE(dev->tx_audio_enable) ? "on" : "off",
			   mz0380_name_or(tx_color_names,
					  ARRAY_SIZE(tx_color_names),
					  READ_ONCE(dev->tx_color_mode)),
			   dev->it66121_muted, dev->it66121_mode_sets,
			   mz0380_tx_sync_emb ? "SyncEmb" : "ExtSync",
			   mz0380_tx_out_rgb ? "RGB" : "YUV422");
		seq_printf(m, "  procamp    : brightness=%d contrast=%d saturation=%d hue=%d (%s)\n",
			   dev->brightness, dev->contrast, dev->saturation,
			   dev->hue, dev->procamp_active ? "active" : "bypass");
		seq_printf(m, "  video ctrls: rgb_range=%s color_matrix=%s input_csc=%s scale_filter=%s aspect=%s deinterlace=%s nosig=%s hflip=%u vflip=%u\n",
			   mz0380_name_or(rgb_range_names,
					  ARRAY_SIZE(rgb_range_names),
					  READ_ONCE(dev->rgb_range_override)),
			   mz0380_name_or(cmatrix_names,
					  ARRAY_SIZE(cmatrix_names),
					  READ_ONCE(dev->color_matrix_override)),
			   mz0380_name_or(icsc_names,
					  ARRAY_SIZE(icsc_names),
					  READ_ONCE(dev->input_csc_override)),
			   mz0380_name_or(scale_names,
					  ARRAY_SIZE(scale_names),
					  READ_ONCE(dev->scale_filter)),
			   mz0380_name_or(aspect_names,
					  ARRAY_SIZE(aspect_names),
					  READ_ONCE(dev->aspect_mode)),
			   mz0380_name_or(deint_names,
					  ARRAY_SIZE(deint_names),
					  READ_ONCE(dev->deinterlace_mode)),
			   mz0380_name_or(nosig_names,
					  ARRAY_SIZE(nosig_names),
					  READ_ONCE(dev->no_signal_pattern)),
			   READ_ONCE(dev->hflip) ? 1u : 0u,
			   READ_ONCE(dev->vflip) ? 1u : 0u);
		mz0380_state_pipeline(m, dev);
		mz0380_state_delivery(m, dev);
		mz0380_state_audio(m, dev);
		mz0380_state_receiver(m, dev);
	}
	mutex_unlock(&mz0380_devlist_lock);
	return 0;
}

/* ---- /proc/mz0380-hdmi --------------------------------------------------- */

static int mz0380_hdmi_watch(struct mz0380_dev *dev, const char *args)
{
	unsigned int secs = 20;

	if (*args && kstrtouint(args, 10, &secs))
		return -EINVAL;
	return mz0380_mst3367_watch(dev, clamp(secs, 1u, 120u));
}

static int mz0380_hdmi_hpd(struct mz0380_dev *dev, const char *args)
{
	unsigned int n = 5, gap = 4000;

	if (*args && sscanf(args, "%u %u", &n, &gap) < 1)
		return -EINVAL;
	return mz0380_mst3367_hpd_pulse(dev, clamp(n, 1u, 20u),
					clamp(gap, 200u, 10000u));
}

static int mz0380_hdmi_edid(struct mz0380_dev *dev, const char *args)
{
	return mz0380_mst3367_reload_edid(dev);
}

/*
 * M237: the CSC matrix is chosen from BANK2 0x48 at stream start and never
 * revisited, and a persistent pipeline survives a source mode change - so a
 * source that switches colour space keeps the old matrix. This re-reads and
 * re-applies it by hand.
 */
static int mz0380_hdmi_csc(struct mz0380_dev *dev, const char *args)
{
	int ret = mz0380_mst3367_refresh_colourspace(dev);

	if (!ret)
		mz0380_mst3367_apply_csc_mode(dev);
	return ret;
}

static int mz0380_hdmi_tx(struct mz0380_dev *dev, const char *args)
{
	return mz0380_it66121_diag(dev, args);
}

static const struct {
	const char *name;
	int (*fn)(struct mz0380_dev *dev, const char *args);
	const char *help;
} mz0380_hdmi_cmds[] = {
	{ "watch", mz0380_hdmi_watch,
	  "watch [secs]     log the receiver's detect state to dmesg (default 20 s)" },
	{ "csc", mz0380_hdmi_csc,
	  "csc              re-read the source colour space and re-apply the CSC" },
	{ "tx", mz0380_hdmi_tx,
	  "tx [ext|emb|rgb|yuv|edid|reinit|mute]  inspect or re-apply IT66121 HDMI passthrough" },
	{ "hpd", mz0380_hdmi_hpd,
	  "hpd [n] [gap_ms] pulse hot-plug n times (default 5 x 4000 ms)" },
	{ "edid", mz0380_hdmi_edid,
	  "edid             re-push the EDID and re-pulse hot-plug" },
};

static int mz0380_proc_hdmi_show(struct seq_file *m, void *v)
{
	unsigned int i;

	seq_puts(m, "usage: echo '<command>' > /proc/mz0380-hdmi   (root; results go to dmesg)\n");
	for (i = 0; i < ARRAY_SIZE(mz0380_hdmi_cmds); i++)
		seq_printf(m, "  %s\n", mz0380_hdmi_cmds[i].help);
	seq_puts(m, "Each command drives the receiver over the card's mailbox; avoid them while capturing.\n");
	return 0;
}

static struct mz0380_dev *mz0380_find_dev_by_pci(struct pci_dev *pdev)
{
	struct mz0380_dev *dev, *found = NULL;

	mutex_lock(&mz0380_devlist_lock);
	list_for_each_entry(dev, &mz0380_devlist, devlist) {
		if (dev->pci == pdev) {
			found = dev;
			break;
		}
	}
	mutex_unlock(&mz0380_devlist_lock);
	return found;
}

static ssize_t mz0380_proc_hdmi_write(struct file *file,
				      const char __user *buffer,
				      size_t count, loff_t *ppos)
{
	struct mz0380_dev *dev;
	char *buf, *cmd, *args;
	unsigned int i;
	int ret = -EINVAL;

	if (!count)
		return 0;
	if (*ppos || count >= MZ0380_PROC_CMD_MAX)
		return -EINVAL;

	buf = memdup_user_nul(buffer, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	args = strim(buf);
	cmd = strsep(&args, " \t");
	args = args ? skip_spaces(args) : "";

	for (i = 0; i < ARRAY_SIZE(mz0380_hdmi_cmds); i++) {
		struct pci_dev *pdevs[MZ0380_MAXBOARDS];
		unsigned int n = 0, j;

		if (strcmp(cmd, mz0380_hdmi_cmds[i].name))
			continue;

		mutex_lock(&mz0380_devlist_lock);
		list_for_each_entry(dev, &mz0380_devlist, devlist) {
			if (n < ARRAY_SIZE(pdevs))
				pdevs[n++] = pci_dev_get(dev->pci);
		}
		mutex_unlock(&mz0380_devlist_lock);

		ret = 0;
		for (j = 0; j < n; j++) {
			struct pci_dev *pdev = pdevs[j];
			int r;

			/*
			 * Hold the PCI device lock instead of mz0380_devlist_lock
			 * across potentially long commands (watch/hpd): keeps
			 * /proc/mz0380 and /proc/mz0380-state responsive while
			 * serializing with PCI remove/unbind and S3 PM using
			 * the same lock order (device_lock -> devlist_lock).
			 */
			if (device_lock_interruptible(&pdev->dev)) {
				ret = -ERESTARTSYS;
				pci_dev_put(pdev);
				for (j++; j < n; j++)
					pci_dev_put(pdevs[j]);
				break;
			}
			dev = mz0380_find_dev_by_pci(pdev);
			if (dev) {
				r = mz0380_hdmi_cmds[i].fn(dev, args);
				if (r)
					ret = r;
			}
			device_unlock(&pdev->dev);
			pci_dev_put(pdev);
		}
		break;
	}
	kfree(buf);
	if (ret)
		return ret;
	*ppos += count;
	return count;
}

static int mz0380_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, mz0380_proc_show, NULL);
}

static int mz0380_proc_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, mz0380_proc_state_show, NULL);
}

static int mz0380_proc_hdmi_open(struct inode *inode, struct file *file)
{
	return single_open(file, mz0380_proc_hdmi_show, NULL);
}

static const struct proc_ops mz0380_proc_fops = {
	.proc_open = mz0380_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops mz0380_proc_state_fops = {
	.proc_open = mz0380_proc_state_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static const struct proc_ops mz0380_proc_hdmi_fops = {
	.proc_open = mz0380_proc_hdmi_open,
	.proc_read = seq_read,
	.proc_write = mz0380_proc_hdmi_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static struct proc_dir_entry *mz0380_proc_entry;
static struct proc_dir_entry *mz0380_proc_state_entry;
static struct proc_dir_entry *mz0380_proc_hdmi_entry;

void mz0380_proc_remove(void)
{
	if (mz0380_proc_hdmi_entry) {
		proc_remove(mz0380_proc_hdmi_entry);
		mz0380_proc_hdmi_entry = NULL;
	}
	if (mz0380_proc_state_entry) {
		proc_remove(mz0380_proc_state_entry);
		mz0380_proc_state_entry = NULL;
	}
	if (mz0380_proc_entry) {
		proc_remove(mz0380_proc_entry);
		mz0380_proc_entry = NULL;
	}
}

int mz0380_proc_create(void)
{
	mz0380_proc_entry = proc_create("mz0380", 0444, NULL,
					&mz0380_proc_fops);
	if (!mz0380_proc_entry)
		goto fail;

	mz0380_proc_state_entry = proc_create("mz0380-state", 0444, NULL,
					      &mz0380_proc_state_fops);
	if (!mz0380_proc_state_entry)
		goto fail;

	mz0380_proc_hdmi_entry = proc_create("mz0380-hdmi", 0600, NULL,
					     &mz0380_proc_hdmi_fops);
	if (!mz0380_proc_hdmi_entry)
		goto fail;

	return 0;

fail:
	mz0380_proc_remove();
	return -ENOMEM;
}
