// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 encoder pipeline start/stop.
 *
 * The start sequence is the one the retail Windows driver sends (M82, M216):
 *
 *   STOP(all) . 1.9 s . SET_BUF 02/08/04(/03) . SET_VIC . SET_BUF 04(/03)
 *   . SET_AIC . SET_ENC main . SET_ENC sub . SET_PREVIEW . START
 *
 * Every value below was a module parameter while it was being found; the
 * constants are the values every hardware run since M216 used. SET_VIC forks
 * a fresh encoder process on the card, and the card survives only 8-18 of
 * those per power cycle, so nothing here is ever retried.
 */

#include "mz0380-dma-internal.h"

/* SET_VIC_PARAMS (op 0x29) fields - RE_FINDINGS.md M23, M71, M82, M104. */
#define MZ0380_VIC_FW_TINYVENC7		7	/* streams continuously (M158) */
#define MZ0380_VIC_IN_BT1120P		6
#define MZ0380_VIC_IN_BT1120I		7
#define MZ0380_VIC_COLOR_INFO_HD	0x02010101u	/* HD/DMT (>= 480k px) */
#define MZ0380_VIC_COLOR_INFO_SD_NTSC	0x02060606u	/* SD 60/30 fps */
#define MZ0380_VIC_COLOR_INFO_SD_PAL	0x02050605u	/* SD 50/25 fps */
#define MZ0380_VIC_BITSTREAMS		1	/* byte 28, must be >= 1 */
#define MZ0380_VIC_OSD_SIZE		0x0au	/* byte 30, Windows default */
#define MZ0380_VIC_NOSG_COLOUR		0x80800000	/* neutral grey */

/* SET_ENC_PARAMS (op 0x2d): the Windows 1.1.195.0 values. */
#define MZ0380_ENC_MASK			0x3fff
#define MZ0380_ENC_QUALITY		24
#define MZ0380_ENC_SUB_GOP		30
#define MZ0380_ENC_SUB_BITRATE		4000000
#define MZ0380_ENC_SAFE_FPS		60
#define MZ0380_ENC_SAFE_GOP		60
#define MZ0380_ENC_SAFE_BITRATE		(4 * 1024 * 1024)

/* SET_PREVIEW_PARAMS (op 0x31). */
#define MZ0380_PREVIEW_MASK_BITMAP	0x01	/* M214: whole raw frames */
#define MZ0380_PREVIEW_DIE_EN		1	/* enable for interlaced or force_die_en */
#define MZ0380_PREVIEW_FAKE_FRAME_OFF	1	/* M128: no card NOSG splash */

/* Windows START_PIPE / STOP_STREAMING EVENT_CMD_DONE timeout (0x2faf080 = 5.0 s). */
#define MZ0380_STREAM_CMD_TIMEOUT_MS	5000
/*
 * M139: seeded into BAR0 0x40..0x4c before START. Load-bearing since: the 0x5
 * nibble makes an early BAR0+0x44 read name no valid window-1 slot.
 */
#define MZ0380_TOKEN_SEED		0xa5a5a5a5

#define MZ0380_SPAWN_WARN		8

/* A frame divisor of 1 can never fire (counter % 1 is never 1). */
static u32 mz0380_frame_divisor(void)
{
	u32 divisor = mz0380_h264_frame_divisor;

	return (divisor == 1 || divisor > U8_MAX) ? 2 : divisor;
}

/*
 * Build the 10-word SET_ENC_PARAMS (0x2d) payload shared by pipeline startup
 * (mask = 0x3fff) and live masked updates matching e60MZ0380.X64.SYS
 * (0x14028c2b0..0x14028c7d2, 0x14028e5c1..0x14028ece5) byte-for-byte:
 *   enc[0] = mask (0x02=gop, 0x04=quality+qp_min+qp_max, 0x08=profile,
 *                  0x10=rc_mode, 0x20=force_idr, 0x40=bitrate, 0x80=skip,
 *                  0x100=avg, 0x200=entropy, 0x400=sar, 0x2800=resize+crop,
 *                  0x3fff=all)
 *   enc[1] = ch | (sub<<8) | (fps<<16) | (gop<<24)
 *   enc[2] = quality | (win_profile<<8) | ((rc_mode & 0x3)<<16) |
 *            (force_idr<<24)
 *            where win_profile: 0=Default(High), 1=Baseline, 2=Main, 3=High
 *   enc[3] = bitrate (bps)
 *   enc[4] = (skip & 0xff) | (avg<<8) | (win_entropy<<16) | (osd_seq<<24)
 *            where win_entropy: 0=Default(CABAC), 1=CAVLC, 2=CABAC
 *   enc[5] = ((sar_x & 0xffff)<<16) | (sar_y & 0xffff)
 *   enc[6] = ((out_w & 0xffff)<<16) | (out_h & 0xffff) (0 = native source)
 *   enc[7] = ((crop.left & 0xffff)<<16) | (crop.top & 0xffff)
 *   enc[8] = ((crop.width & 0xffff)<<16) | (crop.height & 0xffff)
 *   enc[9] = (qp_min || qp_max) ? ((qmin<<16) | qmax) : 0
 */
static void mz0380_fill_enc_params(struct mz0380_dev *dev, u32 enc[10],
				   u32 fps, bool sub, u32 mask,
				   u32 *gop_out, u32 *bitrate_out)
{
	unsigned long flags;
	u32 gop, bitrate, out_w, out_h;
	u8 profile, rc_mode, qp_min, qp_max, entropy;
	u8 win_profile, win_entropy;
	u16 sar_x, sar_y;
	struct v4l2_rect crop;
	/*
	 * M204: payload byte 20 is tinyvenc7's `skip`. Zero selects the
	 * all-frame schedule bitmap (M205: ~60 fps from 60 Hz input).
	 */
	u32 skip = mz0380_frame_divisor();
	bool force_idr = (mask == 0x20u);
	bool default_startup;

	spin_lock_irqsave(&dev->enc_cfg_lock, flags);
	gop = sub ? (dev->capture.sub_gop ?: MZ0380_ENC_SUB_GOP) :
		    dev->capture.enc_gop;
	bitrate = sub ? (dev->capture.sub_bitrate ?: MZ0380_ENC_SUB_BITRATE) :
			dev->capture.enc_bitrate;
	profile = min_t(u8, dev->capture.enc_profile, 2u);
	rc_mode = dev->capture.enc_rc_mode & 0x3u;
	qp_min = min_t(u8, dev->capture.enc_qp_min, 51u);
	qp_max = min_t(u8, dev->capture.enc_qp_max, 51u);
	entropy = dev->capture.enc_entropy & 1u;
	sar_x = dev->capture.enc_sar_x;
	sar_y = dev->capture.enc_sar_y;
	out_w = sub ? dev->capture.sub_out_width : dev->capture.enc_out_width;
	out_h = sub ? dev->capture.sub_out_height : dev->capture.enc_out_height;
	crop = sub ? dev->capture.sub_crop : dev->capture.enc_crop;
	spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);

	if (!fps || fps > U8_MAX)
		fps = MZ0380_ENC_SAFE_FPS;
	if (!gop || gop > U8_MAX)
		gop = sub ? MZ0380_ENC_SUB_GOP : MZ0380_ENC_SAFE_GOP;
	if (bitrate < MZ0380_MIN_BITRATE || bitrate > MZ0380_MAX_BITRATE)
		bitrate = sub ? MZ0380_ENC_SUB_BITRATE : MZ0380_ENC_SAFE_BITRATE;

	default_startup = (mask == MZ0380_ENC_MASK && profile == 2u &&
			   rc_mode == 0u && entropy == 1u);
	win_profile = default_startup ? 0u : (profile + 1u);
	win_entropy = default_startup ? 0u : (entropy ? 2u : 1u);

	memset(enc, 0, sizeof(u32) * 10);
	enc[0] = mask;
	enc[1] = (gop << 24) | (fps << 16) | ((sub ? 1u : 0u) << 8);
	enc[2] = MZ0380_ENC_QUALITY |
		 ((u32)win_profile << 8) |
		 ((u32)(rc_mode & 0x3u) << 16) |
		 (force_idr ? (1u << 24) : 0u);
	enc[3] = bitrate;
	enc[4] = (skip & 0xffu) | ((u32)win_entropy << 16);
	enc[5] = ((u32)(sar_x & 0xffffu) << 16) | (sar_y & 0xffffu);
	enc[6] = (out_w && out_h) ?
		 (((u32)(out_w & 0xffffu) << 16) | (out_h & 0xffffu)) : 0u;
	if (crop.width && crop.height) {
		u32 src_w = dev->pipeline_source_width ?: dev->capture.source_width;
		u32 src_h = dev->pipeline_source_height ?: dev->capture.source_height;
		u32 cl = crop.left > 0 ? ((u32)crop.left & ~0xfu) : 0u;
		u32 ct = crop.top > 0 ? ((u32)crop.top & ~1u) : 0u;
		u32 cw = max_t(u32, crop.width & ~1u, 128u);
		u32 ch = max_t(u32, crop.height & ~1u, 64u);

		if (src_w >= 128u) {
			if (cl > src_w - 128u)
				cl = (src_w - 128u) & ~0xfu;
			if (cw > src_w - cl)
				cw = (src_w - cl) & ~1u;
		}
		if (src_h >= 64u) {
			if (ct > src_h - 64u)
				ct = (src_h - 64u) & ~1u;
			if (ch > src_h - ct)
				ch = (src_h - ct) & ~1u;
		}
		enc[7] = ((cl & 0xffffu) << 16) | (ct & 0xffffu);
		enc[8] = ((cw & 0xffffu) << 16) | (ch & 0xffffu);
	}
	if (qp_min || qp_max) {
		u32 qmin = qp_min ? qp_min : 5u;
		u32 qmax = qp_max ? qp_max : 51u;

		if (qmin > qmax)
			swap(qmin, qmax);
		enc[9] = (qmin << 16) | qmax;
	}

	if (gop_out)
		*gop_out = gop;
	if (bitrate_out)
		*bitrate_out = bitrate;
}

/*
 * One encoder stream. Windows always configures both, main then sub (M82);
 * main carries V4L2 bitrate/GOP, sub carries substream bitrate/GOP.
 */
static int mz0380_stream_configure_encoder(struct mz0380_dev *dev, u32 fps,
					   bool sub)
{
	u32 enc[10];

	mz0380_fill_enc_params(dev, enc, fps, sub, MZ0380_ENC_MASK, NULL, NULL);

	/* Match Windows' strict EVENT_CMD_DONE wait (r9d=1, 5.0 s). */
	return mz0380_send_command_event(dev, MZ0380_CMD_SET_ENC_PARAMS, enc,
					 ARRAY_SIZE(enc), NULL,
					 MZ0380_STREAM_CMD_TIMEOUT_MS);
}

/*
 * Live masked SET_ENC_PARAMS (0x2d) update matching Windows
 * 0x14028e5c1..0x14028ece5.
 */
int mz0380_stream_update_enc(struct mz0380_dev *dev, bool sub, u32 mask)
{
	u32 enc[10];
	u32 fps, gop = 0, bitrate = 0;
	int ret;

	if (!READ_ONCE(dev->pipeline_running) || !dev->dma_armed)
		return 0;
	if (sub && !READ_ONCE(dev->pipeline_substream))
		return 0;

	fps = dev->pipeline_source_fps ?: dev->capture.source_fps ?:
	      MZ0380_ENC_SAFE_FPS;
	mz0380_fill_enc_params(dev, enc, fps, sub, mask, &gop, &bitrate);

	ret = mz0380_send_command_event(dev, MZ0380_CMD_SET_ENC_PARAMS, enc,
					ARRAY_SIZE(enc), NULL,
					MZ0380_STREAM_CMD_TIMEOUT_MS);
	if (!ret) {
		unsigned long flags;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		if (sub) {
			if (mask & 0x40u)
				dev->pipeline_sub_bitrate = bitrate;
			if (mask & 0x02u)
				dev->pipeline_sub_gop = gop;
		} else {
			if (mask & 0x40u)
				dev->pipeline_enc_bitrate = bitrate;
			if (mask & 0x02u)
				dev->pipeline_enc_gop = gop;
		}
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
	}
	return ret;
}

int mz0380_stream_force_idr(struct mz0380_dev *dev, bool sub)
{
	return mz0380_stream_update_enc(dev, sub, 0x20u);
}

/*
 * op 0x31, which closes every Windows capture start. M128 decoded its payload:
 * [4..7]=mask [8]=ch [9]=fps [10]=skip [11]=avg [12]=die_en [14]=fake_frame_off.
 *
 * M218: mask bit 0 is what makes the card write whole raw frames instead of
 * 16-byte stubs (M214), so it follows the format the application chose.
 */
static int mz0380_stream_set_preview(struct mz0380_dev *dev, u32 fps,
				     bool want_raw)
{
	u32 post[5] = { 0 };
	bool want_die = READ_ONCE(dev->deinterlace_mode) == MZ0380_DEINT_CARD_HW &&
			(dev->capture.source_interlaced || mz0380_force_die_en);
	u32 die_en = want_die ? MZ0380_PREVIEW_DIE_EN : 0;

	post[0] = want_raw ? MZ0380_PREVIEW_MASK_BITMAP : 0;
	post[1] = (fps & 0xff) << 8 | (mz0380_post_skip & 0xff) << 16;
	post[2] = die_en | MZ0380_PREVIEW_FAKE_FRAME_OFF << 16;

	return mz0380_send_command_event(dev, MZ0380_CMD_POST_PROC, post,
					 ARRAY_SIZE(post), NULL,
					 MZ0380_STREAM_CMD_TIMEOUT_MS);
}

/*
 * STOP_STREAMING as Windows sends it: word[2] = 0xFFFFFFFF ("all channels"),
 * count 3 (M82), waiting strictly for EVENT_CMD_DONE so the card's 2 s
 * SIGINT->killall -9 teardown completes before any new SET_VIC.
 */
static int mz0380_stream_stop_all(struct mz0380_dev *dev,
				  unsigned int timeout_ms)
{
	u32 stop_all = 0xffffffffu;

	return mz0380_send_command_event(dev, MZ0380_CMD_STOP_STREAMING,
					 &stop_all, 1, NULL, timeout_ms);
}

/*
 * M33: SET_AIC_PARAMS on=1 is what releases the card's audio gate, and the
 * encoder will not complete video frames without it - it is part of the video
 * start, not only of audio.
 *
 * M246: with audio enabled, cmd+4 is the audio index and cmd+5 the channel
 * count (Windows: index | chs << 8 | 16 << 16), which makes the card launch its
 * capture program. Each SET_AIC starts another one, so a video-only load keeps
 * the layout every video run was validated with. The extra copies are
 * harmless (M258): a later one blocks in its open of the card's I2S device, or
 * exits, while the first holds it.
 */
static int mz0380_stream_set_aic(struct mz0380_dev *dev)
{
	u32 chs = READ_ONCE(dev->audio_channels) ?: mz0380_aic_channels;
	u32 freq = mz0380_audio_effective_rate(dev);
	u32 period_frames = mz0380_audio_effective_period_frames(dev);
	u32 periods = READ_ONCE(mz0380_aic_periods) ?: 4u;
	u32 chunk_bytes = (u32)clamp_t(u64,
				       (u64)period_frames * periods * 4ULL,
				       256ULL, (u64)MZ0380_AUDIO_SLOT_SIZE);
	u32 card_chs;
	u32 word0;
	u32 aic[4];
	int ret;

	/*
	 * Clamp to 2/4/6/8 (preserving legacy mono=1 if requested); card
	 * expects 8 whenever chs > 2 (Windows 0x14028c08d).
	 */
	if (chs <= 2)
		card_chs = (chs == 1) ? 1u : 2u;
	else
		card_chs = 8u;

	word0 = dev->audio_capable ?
		((card_chs & 0xff) << 8 |
		 (u32)(mz0380_aic_bits & 0xffff) << 16) :
		((card_chs & 0xff) |
		 (u32)(card_chs == 1 ? 1 : 0) << 8 |
		 (u32)(mz0380_aic_bits & 0xffff) << 16);
	aic[0] = word0;
	aic[1] = freq;
	aic[2] = (period_frames & 0xffff) |
		 (u32)(periods & 0xffff) << 16;
	aic[3] = 1u | (u32)(mz0380_aic_int_mode & 0xff) << 8;	/* on=1 */

	ret = mz0380_send_command_event(dev, MZ0380_CMD_SET_AIC_PARAMS, aic,
					ARRAY_SIZE(aic), NULL,
					MZ0380_STREAM_CMD_TIMEOUT_MS);
	if (ret)
		return ret;

	/*
	 * Multi-channel Yuan boards (subdevice nibbles [3:0]==2 and [7:4]==0xc)
	 * require a second SET_AIC on ai_idx + 4 with mono=1, aic_int_mode=0.
	 */
	if (dev->audio_capable && card_chs > 2 &&
	    (dev->pci->subsystem_device & 0xf) == 2 &&
	    ((dev->pci->subsystem_device >> 4) & 0xf) == 0xc) {
		u32 aic2[4] = {
			((MZ0380_STREAM_VIDEO_CHANNEL + 4u) & 0xff) |
			(1u << 8) |
			((u32)(mz0380_aic_bits & 0xffff) << 16),
			freq,
			(period_frames & 0xffff) |
			((u32)(periods & 0xffff) << 16),
			1u,	/* on=1, aic_int_mode=0 */
		};

		ret = mz0380_send_command_event(dev, MZ0380_CMD_SET_AIC_PARAMS,
						aic2, ARRAY_SIZE(aic2), NULL,
						MZ0380_STREAM_CMD_TIMEOUT_MS);
	}
	if (!ret) {
		WRITE_ONCE(dev->pipeline_audio_rate, freq);
		WRITE_ONCE(dev->pipeline_audio_channels, card_chs);
		WRITE_ONCE(dev->pipeline_audio_chunk_bytes, chunk_bytes);
	}
	return ret;
}

static void mz0380_stream_aic_off(struct mz0380_dev *dev)
{
	u32 aic_off[4] = { 0 };
	int ret;

	ret = mz0380_send_command_event(dev, MZ0380_CMD_SET_AIC_PARAMS, aic_off,
					ARRAY_SIZE(aic_off), NULL,
					MZ0380_STREAM_CMD_TIMEOUT_MS);
	dev_warn(&dev->pci->dev, "failed-start unwind: SET_AIC(on=0) ret=%d\n",
		 ret);
	dev->aic_armed = false;
	WRITE_ONCE(dev->pipeline_audio_rate, 0);
	WRITE_ONCE(dev->pipeline_audio_channels, 0);
	WRITE_ONCE(dev->pipeline_audio_chunk_bytes, 0);
}

/*
 * SET_VIC_PARAMS. The mailbox puts the opcode at struct[0..3] and params[i] at
 * struct[4 + 4i]; field map verified against video_capture_mgr (M23, M71):
 *   [4]=ch [5]=fps [6]=fw [7]=input format (6 BT1120p, 7 BT1120i)
 *   [8..11]=output w/h [12]=output format [16..19]=color_info
 *   [24..27]=VIC input w/h [28]=bitstream_num [30]=osd_size [31]=is_nosg
 *   [33]=fast_kill [34]=frame interrupt enable [36..39]=no-signal colour
 */
static int mz0380_stream_set_vic(struct mz0380_dev *dev, u32 fps,
				 u32 in_w, u32 in_h, bool want_sub)
{
	bool interlaced = dev->capture.source_interlaced;
	u32 bitstream_num = want_sub ? 2u : MZ0380_VIC_BITSTREAMS;
	u32 params[9] = { 0 };
	u32 color_info;

	fps = clamp_t(u32, fps, 1u, 255u);
	if ((u64)in_w * in_h < 480000ULL)
		color_info = (fps == 50 || fps == 25) ?
			     MZ0380_VIC_COLOR_INFO_SD_PAL :
			     MZ0380_VIC_COLOR_INFO_SD_NTSC;
	else
		color_info = MZ0380_VIC_COLOR_INFO_HD;

	params[0] = fps << 8 | MZ0380_VIC_FW_TINYVENC7 << 16 |
		    (interlaced ? MZ0380_VIC_IN_BT1120I :
				  MZ0380_VIC_IN_BT1120P) << 24;
	/* Always capture at native HDMI source geometry; raw nodes scale on copy. */
	params[1] = (in_h & 0xffff) << 16 | (in_w & 0xffff);
	params[3] = color_info;
	params[5] = (in_h & 0xffff) << 16 | (in_w & 0xffff);
	params[6] = bitstream_num | (MZ0380_VIC_OSD_SIZE << 16);
	params[8] = MZ0380_VIC_NOSG_COLOUR;

	/*
	 * M169: counted on the fire, not the result - a SET_VIC that times out
	 * may still have forked an encoder, and a budget that only counted
	 * successes would under-report exactly when the card is in trouble.
	 */
	dev->encoder_spawns++;
	if (dev->encoder_spawns == MZ0380_SPAWN_WARN)
		dev_warn(&dev->pci->dev,
			 "%u encoder spawns since load - the card has wedged in the 8-18 range before (recovery is a mains-off cold boot). The budget is per POWER CYCLE: scripts/mz0380-spawns.sh has the running total\n",
			 dev->encoder_spawns);
	return mz0380_send_command_event(dev, MZ0380_CMD_SET_VIC_PARAMS, params,
					 ARRAY_SIZE(params), NULL,
					 MZ0380_STREAM_CMD_TIMEOUT_MS);
}

/* SET_ENC main + sub, then SET_PREVIEW: the Windows tail, which is the kick. */
static int mz0380_stream_encoder_tail(struct mz0380_dev *dev, u32 fps,
				      bool want_raw)
{
	int ret;

	ret = mz0380_stream_configure_encoder(dev, fps, false);
	if (!ret)
		ret = mz0380_stream_configure_encoder(dev, fps, true);
	if (!ret)
		ret = mz0380_stream_set_preview(dev, fps, want_raw);
	return ret;
}

/*
 * M139: seed the frame-token registers before the card can touch them; its
 * store_channel_done() rewrites one nibble per channel, so the seed makes a
 * report visible and keeps an early window-1 read from naming a valid slot.
 */
static void mz0380_stream_seed_tokens(struct mz0380_dev *dev)
{
	mz_mmio_write(dev, MZ0380_MB_EVT_PAYLOAD0, MZ0380_TOKEN_SEED);
	mz_mmio_write(dev, MZ0380_MB_EVT_PAYLOAD1, MZ0380_TOKEN_SEED);
	mz_mmio_write(dev, MZ0380_MB_EVT_PAYLOAD2, MZ0380_TOKEN_SEED);
	mz_mmio_write(dev, MZ0380_MB_EVT_PAYLOAD3, MZ0380_TOKEN_SEED);
	wmb();
}

static void mz0380_pipeline_record(struct mz0380_dev *dev, u32 fps,
				   u32 in_w, u32 in_h, bool want_raw,
				   bool want_sub)
{
	unsigned long flags;

	WRITE_ONCE(dev->pipeline_running, true);
	WRITE_ONCE(dev->pipeline_reconfigure_pending, false);
	WRITE_ONCE(dev->pipeline_start_failed, false);
	dev->pipeline_width = in_w;
	dev->pipeline_height = in_h;
	dev->pipeline_source_width = in_w;
	dev->pipeline_source_height = in_h;
	dev->pipeline_source_fps = fps;
	dev->pipeline_source_interlaced = dev->capture.source_interlaced;
	WRITE_ONCE(dev->pipeline_raw, want_raw);
	WRITE_ONCE(dev->pipeline_substream, want_sub);
	spin_lock_irqsave(&dev->enc_cfg_lock, flags);
	dev->pipeline_enc_bitrate = dev->capture.enc_bitrate;
	dev->pipeline_enc_gop = dev->capture.enc_gop;
	dev->pipeline_sub_bitrate = dev->capture.sub_bitrate;
	dev->pipeline_sub_gop = dev->capture.sub_gop;
	spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
	dev->pipeline_attach_count++;
	WRITE_ONCE(dev->last_h264_frame_stamp, jiffies);
	WRITE_ONCE(dev->raw_last_live, jiffies);
}

int mz0380_dma_start(struct mz0380_dev *dev)
{
	u32 in_w = dev->capture.source_width ?: dev->detected_timings.bt.width;
	u32 in_h = dev->capture.source_height ?: dev->detected_timings.bt.height;
	u32 fps = dev->capture.source_fps ?:
		  mz0380_source_fps(&dev->detected_timings) ?: 60;
	/*
	 * Enable raw preview frames whenever any raw node is active OR raw is
	 * the default delivery mode, so raw and H.264 nodes can share a single
	 * persistent hardware pipeline without spending extra encoder spawns.
	 */
	bool want_raw = mz0380_any_raw_streaming(dev) || mz0380_raw_deliver;
	bool want_sub = dev->sub_capable && mz0380_any_sub_streaming(dev);
	bool aic_newly_armed = false;
	bool vic_fired = false;
	int ret;

	if (!dev->dma_armed)
		return -ENODEV;
	if (!in_w)
		in_w = dev->capture.width ?: 1920;
	if (!in_h)
		in_h = dev->capture.height ?: 1080;

	/*
	 * Synchronous STOP_STREAMING(all) waiting strictly for EVENT_CMD_DONE
	 * (5.0 s, matching Windows 0x2faf080) so video_capture_mgr finishes its
	 * 2 s SIGINT->killall -9 teardown before we program buffers and SET_VIC.
	 */
	ret = mz0380_stream_stop_all(dev, MZ0380_STREAM_CMD_TIMEOUT_MS);
	if (ret)
		dev_warn(&dev->pci->dev,
			 "pre-start STOP_STREAMING(all) returned %d; continuing\n",
			 ret);
	dev->aic_armed = false;

	ret = mz0380_dma_program_bufs(dev);
	if (ret)
		goto err_buffers;

	/*
	 * Match Windows 0x14028a34c..0x14028a37c: clear BAR0+0x50..0x5c before
	 * SET_VIC so no stale enc_stat handshake byte survives from a prior run.
	 */
	mz_mmio_write(dev, MZ0380_MB_ENC_STATUS + 0, MZ0380_MB_ENC_STAT_FREE);
	mz_mmio_write(dev, MZ0380_MB_ENC_STATUS + 4, MZ0380_MB_ENC_STAT_FREE);
	mz_mmio_write(dev, MZ0380_MB_ENC_STATUS + 8, MZ0380_MB_ENC_STAT_FREE);
	mz_mmio_write(dev, MZ0380_MB_ENC_STATUS + 12, MZ0380_MB_ENC_STAT_FREE);
	wmb();

	vic_fired = true;
	ret = mz0380_stream_set_vic(dev, fps, in_w, in_h, want_sub);
	if (ret)
		goto err;

	/*
	 * SET_VIC creates a fresh tinyvenc process and card-side channel state
	 * may be rebuilt at that boundary, so re-register the encoded window
	 * (it does not wake the encoder, so cannot race an encoded DMA).
	 */
	ret = mz0380_h264_program_bufs(dev);
	if (ret)
		goto err;

	/*
	 * Publish pipeline geometry and active streams BEFORE enabling frame
	 * completions so early frames and the first substream IDR are never
	 * dropped or acked against stale state.
	 */
	dev->pipeline_width = in_w;
	dev->pipeline_height = in_h;
	dev->pipeline_source_width = in_w;
	dev->pipeline_source_height = in_h;
	dev->pipeline_source_fps = fps;
	dev->pipeline_source_interlaced = dev->capture.source_interlaced;
	WRITE_ONCE(dev->pipeline_raw, want_raw);
	WRITE_ONCE(dev->pipeline_substream, want_sub);

	/* Accept completions only once every slot has its poison baseline. */
	mz0380_frame_events_start(dev);

	/*
	 * M40: declare every bitstream slot free before the encoder starts; a
	 * stale 1 left by a previous stream makes it skip every frame.
	 */
	mz_mmio_write(dev, MZ0380_MB_ENC_STATUS, MZ0380_MB_ENC_STAT_FREE);
	wmb();
	if (want_sub)
		mz0380_enc_sub_stat_ack(dev);

	if (mz0380_aic_every_frame || !dev->aic_armed) {
		bool was_armed = dev->aic_armed;

		ret = mz0380_stream_set_aic(dev);
		if (ret)
			goto err;
		dev->aic_armed = true;
		aic_newly_armed = !was_armed;
	}

	/*
	 * M130/M133: the source is locked by now, so pick the receiver's CSC
	 * mode from the colour space it is actually sending. The output diag
	 * runs first because its read of BANK2 0x48 is the one that works, and
	 * it caches the value the CSC choice then uses.
	 */
	mz0380_mst3367_output_diag(dev, "before START");
	mz0380_mst3367_apply_csc_mode(dev);

	ret = mz0380_stream_encoder_tail(dev, fps, want_raw);
	if (ret)
		goto err;

	mz0380_stream_seed_tokens(dev);

	/*
	 * Match Windows 0x14028cd9e: send START_STREAMING with word[2] =
	 * 0xffffffff ("all channels", nparams=1) and wait strictly for
	 * EVENT_CMD_DONE (5.0 s). Non-fatal on timeout so capture still runs
	 * if frames arrive.
	 */
	{
		u32 start_all = 0xffffffffu;

		ret = mz0380_send_command_event(dev, MZ0380_CMD_START_STREAMING,
						&start_all, 1, NULL,
						MZ0380_STREAM_CMD_TIMEOUT_MS);
		if (ret)
			dev_warn(&dev->pci->dev,
				 "START_STREAMING(all) returned %d; continuing\n",
				 ret);
	}

	mz0380_pipeline_record(dev, fps, in_w, in_h, want_raw, want_sub);
	dev_info(&dev->pci->dev,
		 "encoder started: %ux%u%c@%u -> %s%s, die_en=%u, encoder spawn %u since load\n",
		 in_w, in_h, dev->capture.source_interlaced ? 'i' : 'p', fps,
		 want_raw ? "raw+H.264" : "H.264",
		 want_sub ? "+sub" : "",
		 (READ_ONCE(dev->deinterlace_mode) == MZ0380_DEINT_CARD_HW &&
		  (dev->capture.source_interlaced || mz0380_force_die_en)) ? 1u : 0u,
		 dev->encoder_spawns);
	return 0;

err_buffers:
	dev_warn(&dev->pci->dev, "SET_BUF failed (%d) - frames cannot flow\n",
		 ret);
err:
	/*
	 * SET_VIC forks an encoder process before it replies. Every failure
	 * after the doorbell therefore owes the card a STOP, including a
	 * SET_VIC timeout; otherwise retries consume the small spawn budget.
	 */
	if (vic_fired)
		dev_warn(&dev->pci->dev,
			 "stream start failed (%d) after SET_VIC; best-effort STOP_STREAMING ret=%d\n",
			 ret,
			 mz0380_stream_stop_all(dev,
						MZ0380_STREAM_CMD_TIMEOUT_MS));
	if (aic_newly_armed)
		mz0380_stream_aic_off(dev);
	mz0380_dma_flush_events(dev);
	WRITE_ONCE(dev->pipeline_raw, false);
	WRITE_ONCE(dev->pipeline_substream, false);
	WRITE_ONCE(dev->pipeline_audio_rate, 0);
	WRITE_ONCE(dev->pipeline_audio_channels, 0);
	WRITE_ONCE(dev->pipeline_audio_chunk_bytes, 0);
	return ret;
}

/*
 * M245: leave the card idle for a reboot, kexec or suspend. A persistent
 * pipeline outlives every STREAMOFF and is otherwise only stopped at unload,
 * so a warm reboot would hand the next boot a card still DMAing into IOVAs
 * nothing had mapped yet. Safe on a card that is not streaming.
 */
void mz0380_dma_quiesce(struct mz0380_dev *dev)
{
	unsigned int i;

	for (i = 0; i < dev->nr_nodes; i++)
		WRITE_ONCE(dev->nodes[i].streaming, false);
	atomic_set(&dev->active_streams, 0);
	mz0380_encoder_ctrls_grab(dev, false);
	mz0380_signal_recovery_stop(dev);
	if (dev->dma_armed && READ_ONCE(dev->pipeline_running)) {
		int ret = mz0380_stream_stop_all(dev,
						 MZ0380_STREAM_CMD_TIMEOUT_MS);

		dev_info(&dev->pci->dev,
			 "quiesce: STOP_STREAMING(all channels) ret=%d\n", ret);
		WRITE_ONCE(dev->pipeline_running, false);
		dev->aic_armed = false;
	}
	mz0380_dma_flush_events(dev);
	WRITE_ONCE(dev->pipeline_raw, false);
	WRITE_ONCE(dev->pipeline_substream, false);
	WRITE_ONCE(dev->pipeline_audio_rate, 0);
	WRITE_ONCE(dev->pipeline_audio_channels, 0);
	WRITE_ONCE(dev->pipeline_audio_chunk_bytes, 0);
}

/*
 * Stop the card's encoder and nothing else. M256: the signal monitor replaces
 * a pipeline inside a streaming session with this, so it must neither end the
 * session nor cancel the monitor - which is the work it is called from.
 */
void mz0380_dma_stop_encoder(struct mz0380_dev *dev)
{
	if (dev->dma_armed && READ_ONCE(dev->pipeline_running)) {
		int ret = mz0380_stream_stop_all(dev,
						 MZ0380_STREAM_CMD_TIMEOUT_MS);

		dev_info(&dev->pci->dev,
			 "encoder stopped (ret=%d) after %u attachment(s); %u encoder spawn(s) since load, %llu H.264 / %llu raw frames delivered\n",
			 ret, dev->pipeline_attach_count, dev->encoder_spawns,
			 (unsigned long long)dev->h264_frames_delivered,
			 (unsigned long long)dev->raw_frames_delivered);
		WRITE_ONCE(dev->pipeline_running, false);
		dev->aic_armed = false;
	}
	mz0380_dma_flush_events(dev);
	WRITE_ONCE(dev->pipeline_raw, false);
	WRITE_ONCE(dev->pipeline_substream, false);
	WRITE_ONCE(dev->pipeline_audio_rate, 0);
	WRITE_ONCE(dev->pipeline_audio_channels, 0);
	WRITE_ONCE(dev->pipeline_audio_chunk_bytes, 0);
}

/* The final stop: unload, a pipeline replacement, or a non-persistent STREAMOFF. */
void mz0380_dma_stop(struct mz0380_dev *dev)
{
	mz0380_signal_recovery_stop(dev);
	mz0380_dma_stop_encoder(dev);
}
