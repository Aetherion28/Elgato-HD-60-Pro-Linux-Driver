// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Driver for MZ0380 based capture cards.
 *
 *  ALSA capture of the HDMI audio the card extracts (M246), with a seamless
 *  hrtimer silence fallback when the video pipeline is idle so PipeWire, OBS,
 *  and arecord never time out with EIO while waiting for video capture to start.
 */

#include <linux/hrtimer.h>
#include <linux/version.h>

#include "mz0380.h"

#if IS_ENABLED(CONFIG_SND)

#include <sound/control.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/tlv.h>

struct mz0380_pcm {
	struct snd_card *card;
	struct snd_pcm *pcm;
	/*
	 * Cleared under @lock by unregister, which no longer waits for open
	 * captures: a callback may run after the device is gone, so callbacks
	 * reach it only through here, under the lock (M259).
	 */
	struct mz0380_dev *dev;
	/* Protects everything below against the push from the drain worker. */
	spinlock_t lock;
	struct snd_pcm_substream *substream;
	struct hrtimer silence_timer;
	u64 last_hw_push_ns;
	u64 period_ns;
	bool running;
	unsigned int channels;
	unsigned int period_bytes;
	unsigned int buffer_bytes;
	unsigned int hw_ptr;		/* next byte ALSA will be given    */
	unsigned int period_pos;	/* bytes since the last period      */
	u8 *interleave_buf;		/* 16 KiB staging for 4/6/8-ch PCM  */
};

static const unsigned int mz0380_audio_channel_list[] = { 2, 4, 6, 8 };

static const struct snd_pcm_hw_constraint_list mz0380_audio_channels_constraint = {
	.count = ARRAY_SIZE(mz0380_audio_channel_list),
	.list = mz0380_audio_channel_list,
};

static const unsigned int mz0380_audio_rate_list[] = { 32000, 44100, 48000 };

static const struct snd_pcm_hw_constraint_list mz0380_audio_rates_constraint = {
	.count = ARRAY_SIZE(mz0380_audio_rate_list),
	.list = mz0380_audio_rate_list,
};

static void mz0380_pcm_private_free(struct snd_card *card)
{
	struct mz0380_pcm *pcm = card->private_data;

	if (pcm) {
		kfree(pcm->interleave_buf);
		pcm->interleave_buf = NULL;
	}
}

static struct mz0380_pcm *to_pcm(struct snd_pcm_substream *ss)
{
	return ss->pcm->card->private_data;
}

static enum hrtimer_restart mz0380_silence_timer_fn(struct hrtimer *timer)
{
	struct mz0380_pcm *pcm = container_of(timer, struct mz0380_pcm,
					      silence_timer);
	struct snd_pcm_substream *ss = NULL;
	unsigned long flags;
	bool elapsed = false;
	u64 now;
	u64 period_ns = 0;

	spin_lock_irqsave(&pcm->lock, flags);
	if (!pcm->running || !pcm->substream || !pcm->period_bytes ||
	    !pcm->buffer_bytes || !pcm->period_ns) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return HRTIMER_NORESTART;
	}
	now = ktime_get_ns();
	period_ns = pcm->period_ns;

	/*
	 * Only synthesize silence when hardware DMA audio has not arrived
	 * recently, and never pre-queue extra silence periods ahead of live
	 * HDMI audio if at least one full period is already unread in the
	 * capture ring buffer.
	 */
	if (now > pcm->last_hw_push_ns &&
	    (now - pcm->last_hw_push_ns) >= max_t(u64, period_ns * 2, 60000000ULL)) {
		ss = pcm->substream;
		if (ss->runtime && ss->runtime->dma_area &&
		    ss->runtime->status && ss->runtime->control &&
		    snd_pcm_capture_avail(ss->runtime) < ss->runtime->period_size) {
			u8 *dst = ss->runtime->dma_area;
			size_t len = pcm->period_bytes;

			while (len) {
				size_t chunk = min_t(size_t, len,
						     pcm->buffer_bytes -
						     pcm->hw_ptr);

				memset(dst + pcm->hw_ptr, 0, chunk);
				len -= chunk;
				pcm->hw_ptr = (pcm->hw_ptr + chunk) %
					      pcm->buffer_bytes;
				pcm->period_pos += chunk;
			}
			if (pcm->period_pos >= pcm->period_bytes) {
				pcm->period_pos %= pcm->period_bytes;
				elapsed = true;
			}
			if (pcm->dev)
				pcm->dev->audio_alsa_silence_periods++;
		}
	}
	spin_unlock_irqrestore(&pcm->lock, flags);

	if (elapsed && ss)
		snd_pcm_period_elapsed(ss);

	hrtimer_forward_now(timer, ns_to_ktime(period_ns));
	return HRTIMER_RESTART;
}

static int mz0380_pcm_open(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	unsigned int chans = mz0380_aic_channels;
	unsigned long flags;
	int ret;

	if (mz0380_aic_bits != 16 || chans < 1 || chans > 8) {
		dev_warn(pcm->card->dev,
			 "audio: SET_AIC is %u ch x %u bit; only 1-8 ch x 16 bit is offered\n",
			 chans, mz0380_aic_bits);
		return -EINVAL;
	}

	rt->hw.info = SNDRV_PCM_INFO_INTERLEAVED |
		      SNDRV_PCM_INFO_BLOCK_TRANSFER |
		      SNDRV_PCM_INFO_MMAP |
		      SNDRV_PCM_INFO_MMAP_VALID;
	rt->hw.formats = SNDRV_PCM_FMTBIT_S16_LE;
	rt->hw.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
		       SNDRV_PCM_RATE_48000;
	rt->hw.rate_min = 32000;
	rt->hw.rate_max = 48000;
	rt->hw.channels_min = 2;
	rt->hw.channels_max = 8;
	rt->hw.buffer_bytes_max = 256 * 1024;
	rt->hw.period_bytes_min = 1024;
	rt->hw.period_bytes_max = 64 * 1024;
	rt->hw.periods_min = 2;
	rt->hw.periods_max = 64;

	ret = snd_pcm_hw_constraint_list(rt, 0, SNDRV_PCM_HW_PARAM_CHANNELS,
					 &mz0380_audio_channels_constraint);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_list(rt, 0, SNDRV_PCM_HW_PARAM_RATE,
					 &mz0380_audio_rates_constraint);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_integer(rt, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_minmax(rt, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
					   4096, 256 * 1024);
	if (ret < 0)
		return ret;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->substream = ss;
	pcm->running = false;
	pcm->channels = 2;
	pcm->last_hw_push_ns = 0;
	if (pcm->dev)
		pcm->dev->audio_alsa_opens++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_close(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	struct mz0380_dev *dev;
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	dev = pcm->dev;
	pcm->running = false;
	pcm->substream = NULL;
	if (dev) {
		WRITE_ONCE(dev->audio_rate, 0);
		WRITE_ONCE(dev->audio_channels, 0);
		dev->audio_alsa_closes++;
	}
	spin_unlock_irqrestore(&pcm->lock, flags);

	hrtimer_cancel(&pcm->silence_timer);
	if (dev)
		flush_work(&dev->audio_work);
	return 0;
}

static int mz0380_pcm_hw_params(struct snd_pcm_substream *ss,
				struct snd_pcm_hw_params *p)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned int rate = params_rate(p);
	unsigned int pframes = params_period_size(p);
	unsigned int channels = params_channels(p) ?: 2u;
	u64 pns = rate ? div_u64((u64)pframes * NSEC_PER_SEC, rate) : 20000000ULL;
	unsigned long flags;

	if (pns < 2000000ULL)
		pns = 2000000ULL;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->channels = channels;
	pcm->period_bytes = params_period_bytes(p);
	pcm->buffer_bytes = params_buffer_bytes(p);
	pcm->period_ns = pns;
	if (pcm->dev) {
		WRITE_ONCE(pcm->dev->audio_channels, channels);
		if (mz0380_audio_rate_valid(rate))
			WRITE_ONCE(pcm->dev->audio_rate, rate);
	}
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	unsigned int channels = (rt && rt->channels) ? rt->channels : 2u;
	unsigned int rate = (rt && rt->rate) ? rt->rate : 48000u;
	u64 pns = (rt && rt->period_size && rate) ?
		  div_u64((u64)rt->period_size * NSEC_PER_SEC, rate) : 0;
	unsigned long flags;

	if (pns && pns < 2000000ULL)
		pns = 2000000ULL;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->channels = channels;
	if (pns)
		pcm->period_ns = pns;
	pcm->hw_ptr = 0;
	pcm->period_pos = 0;
	if (pcm->dev) {
		WRITE_ONCE(pcm->dev->audio_channels, channels);
		if (mz0380_audio_rate_valid(rate))
			WRITE_ONCE(pcm->dev->audio_rate, rate);
		pcm->dev->audio_alsa_prepares++;
	}
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

/*
 * Auto-wake the card's persistent DMA pipeline when an ALSA/PipeWire client
 * starts capturing audio while no video node has started the pipeline yet.
 * Spends 1 spawn which stays alive under persistent_h264 and is shared with
 * zero extra spawns when OBS/Discord later open a video node.
 */
static void mz0380_audio_wake_work_fn(struct work_struct *work)
{
	struct mz0380_dev *dev = container_of(work, struct mz0380_dev,
					      audio_wake_work);
	struct v4l2_dv_timings live;
	int ret;

	flush_work(&dev->resume_work);
	mutex_lock(&dev->lock);
	if (READ_ONCE(dev->pipeline_running) || !dev->dma_armed ||
	    dev->fw_state != MZ0380_FW_STATE_READY || !mz0380_persistent_h264)
		goto out;

	if (!dev->signal_locked) {
		if (mz0380_query_signal(dev, &live) != 0)
			goto out;
	}

	WRITE_ONCE(dev->last_h264_frame_stamp, jiffies);
	WRITE_ONCE(dev->raw_last_live, jiffies);
	ret = mz0380_dma_start(dev);
	if (ret)
		dev_warn(&dev->pci->dev,
			 "audio: auto-wake pipeline failed (%d)\n", ret);
	else
		dev_info(&dev->pci->dev,
			 "audio: auto-woke persistent HDMI pipeline for audio-only capture\n");
out:
	mutex_unlock(&dev->lock);
}

static int mz0380_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	u64 pns;

	/* Called with the stream lock held, so no irqsave needed on top. */
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock(&pcm->lock);
		pcm->running = true;
		pns = pcm->period_ns ?: 20000000ULL;
		if (pcm->dev) {
			pcm->dev->audio_alsa_starts++;
			if (!READ_ONCE(pcm->dev->pipeline_running) &&
			    pcm->dev->dma_armed &&
			    pcm->dev->fw_state == MZ0380_FW_STATE_READY &&
			    mz0380_persistent_h264)
				queue_work(MZ0380_SYSTEM_WQ,
					   &pcm->dev->audio_wake_work);
		}
		spin_unlock(&pcm->lock);
		hrtimer_start(&pcm->silence_timer, ns_to_ktime(pns),
			      HRTIMER_MODE_REL);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock(&pcm->lock);
		pcm->running = false;
		if (pcm->dev)
			pcm->dev->audio_alsa_stops++;
		spin_unlock(&pcm->lock);
		hrtimer_try_to_cancel(&pcm->silence_timer);
		return 0;
	}
	return -EINVAL;
}

static snd_pcm_uframes_t mz0380_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);

	return bytes_to_frames(ss->runtime, READ_ONCE(pcm->hw_ptr));
}

static const struct snd_pcm_ops mz0380_pcm_ops = {
	.open      = mz0380_pcm_open,
	.close     = mz0380_pcm_close,
	.hw_params = mz0380_pcm_hw_params,
	.prepare   = mz0380_pcm_prepare,
	.trigger   = mz0380_pcm_trigger,
	.pointer   = mz0380_pcm_pointer,
};

static const DECLARE_TLV_DB_SCALE(mz0380_vol_tlv, -5000, 50, 1);

static int mz0380_ctl_switch_get(struct snd_kcontrol *kctl,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct mz0380_pcm *pcm = snd_kcontrol_chip(kctl);
	unsigned long flags;
	bool muted;

	spin_lock_irqsave(&pcm->lock, flags);
	if (!pcm->dev) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return -ENODEV;
	}
	muted = READ_ONCE(pcm->dev->audio_mute);
	spin_unlock_irqrestore(&pcm->lock, flags);

	ucontrol->value.integer.value[0] = muted ? 0 : 1;
	return 0;
}

static int mz0380_ctl_switch_put(struct snd_kcontrol *kctl,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct mz0380_pcm *pcm = snd_kcontrol_chip(kctl);
	bool new_mute = !ucontrol->value.integer.value[0];
	unsigned long flags;
	int changed;

	spin_lock_irqsave(&pcm->lock, flags);
	if (!pcm->dev) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return -ENODEV;
	}
	changed = (pcm->dev->audio_mute != new_mute);
	WRITE_ONCE(pcm->dev->audio_mute, new_mute);
	spin_unlock_irqrestore(&pcm->lock, flags);
	return changed;
}

static int mz0380_ctl_vol_info(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 100;
	return 0;
}

static int mz0380_ctl_vol_get(struct snd_kcontrol *kctl,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mz0380_pcm *pcm = snd_kcontrol_chip(kctl);
	unsigned long flags;
	u32 vol;

	spin_lock_irqsave(&pcm->lock, flags);
	if (!pcm->dev) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return -ENODEV;
	}
	vol = READ_ONCE(pcm->dev->audio_volume);
	spin_unlock_irqrestore(&pcm->lock, flags);

	ucontrol->value.integer.value[0] = vol;
	return 0;
}

static int mz0380_ctl_vol_put(struct snd_kcontrol *kctl,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct mz0380_pcm *pcm = snd_kcontrol_chip(kctl);
	long val = ucontrol->value.integer.value[0];
	u32 new_vol;
	unsigned long flags;
	int changed;

	if (val < 0 || val > 100)
		return -EINVAL;
	new_vol = (u32)val;

	spin_lock_irqsave(&pcm->lock, flags);
	if (!pcm->dev) {
		spin_unlock_irqrestore(&pcm->lock, flags);
		return -ENODEV;
	}
	changed = (pcm->dev->audio_volume != new_vol);
	WRITE_ONCE(pcm->dev->audio_volume, new_vol);
	spin_unlock_irqrestore(&pcm->lock, flags);
	return changed;
}

static const struct snd_kcontrol_new mz0380_mixer_ctls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Capture Switch",
		.info  = snd_ctl_boolean_mono_info,
		.get   = mz0380_ctl_switch_get,
		.put   = mz0380_ctl_switch_put,
	},
	{
		.iface  = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name   = "Capture Volume",
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
			  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info   = mz0380_ctl_vol_info,
		.get    = mz0380_ctl_vol_get,
		.put    = mz0380_ctl_vol_put,
		.tlv    = { .p = mz0380_vol_tlv },
	},
};

static void mz0380_audio_copy_scaled(u8 *dst, const u8 *src, size_t bytes,
				     u32 gain_q10)
{
	size_t i;

	for (i = 0; i + 1 < bytes; i += 2) {
		s16 sample = (s16)get_unaligned_le16(src + i);
		s32 scaled = ((s32)sample * (s32)gain_q10) >> 10;

		put_unaligned_le16((u16)clamp_t(s32, scaled, -32768, 32767),
				   dst + i);
	}
	if (i < bytes)
		dst[i] = src[i];
}

/*
 * Interleave 4/6/8-ch planar 4 KiB stereo pairs (slot + 0x0000, +0x1000,
 * +0x2000, +0x3000; Windows 0x14027ef84..0x14027f2da) into 32-bit stereo
 * pairs [pair0_dw, pair1_dw, ...] per frame in @dst (size 0x4000).
 * @pair_bytes caps each planar bank to the active low-latency or classic chunk.
 */
static size_t mz0380_audio_interleave_planar(u8 *dst, const u8 *src,
					     size_t len, unsigned int channels,
					     size_t pair_bytes)
{
	unsigned int pairs = channels / 2;
	size_t plane_bytes = min_t(size_t, len, pair_bytes);
	size_t frames = plane_bytes / sizeof(u32);
	u32 *out = (u32 *)dst;
	size_t f;
	unsigned int p;

	if (pairs < 2 || pairs > 4 || !frames)
		return 0;

	for (f = 0; f < frames; f++) {
		for (p = 0; p < pairs; p++) {
			size_t off = (size_t)p * MZ0380_AUDIO_SLOT_SIZE +
				     f * sizeof(u32);
			u32 dw = (off + sizeof(u32) <= len) ?
				 get_unaligned((const u32 *)(src + off)) : 0;

			*out++ = dw;
		}
	}
	return frames * pairs * sizeof(u32);
}

void mz0380_audio_push(struct mz0380_dev *dev, const void *data, size_t len)
{
	struct mz0380_pcm *pcm = READ_ONCE(dev->snd_pcm);
	struct snd_pcm_substream *ss;
	unsigned long flags;
	bool elapsed = false;
	bool muted;
	unsigned int channels;
	u32 vol, gain_q10 = 1024;
	const u8 *src = data;
	size_t pair_bytes = min_t(size_t,
				  READ_ONCE(dev->pipeline_audio_chunk_bytes) ?:
				  mz0380_audio_chunk_bytes(dev),
				  (size_t)MZ0380_AUDIO_SLOT_SIZE);
	size_t push_len;
	u8 *dst;

	if (!pcm) {
		dev->audio_alsa_bails++;
		dev->audio_alsa_bail_why |= 1;
		return;
	}

	channels = READ_ONCE(pcm->channels) ?: 2u;
	if (channels <= 2) {
		/* Fast stereo path (capped to active low-latency or 4 KiB chunk). */
		push_len = min_t(size_t, len, pair_bytes);
	} else if ((channels == 4 || channels == 6 || channels == 8) &&
		   pcm->interleave_buf) {
		push_len = mz0380_audio_interleave_planar(pcm->interleave_buf,
							  data, len, channels,
							  pair_bytes);
		src = pcm->interleave_buf;
	} else {
		return;
	}

	if (!push_len)
		return;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->last_hw_push_ns = ktime_get_ns();
	ss = pcm->substream;
	if (!ss || !pcm->running || !pcm->buffer_bytes || !pcm->period_bytes ||
	    !ss->runtime || !ss->runtime->dma_area ||
	    (pcm->channels ?: 2u) != channels) {
		dev->audio_alsa_bails++;
		if (!ss)
			dev->audio_alsa_bail_closed++;
		else if (!pcm->running)
			dev->audio_alsa_bail_idle++;
		dev->audio_alsa_bail_why |= (!ss ? 2 : 0) |
			(!pcm->running ? 4 : 0) |
			(!pcm->buffer_bytes || !pcm->period_bytes ? 8 : 0) |
			(ss && (!ss->runtime || !ss->runtime->dma_area) ? 16 : 0);
		spin_unlock_irqrestore(&pcm->lock, flags);
		return;
	}
	muted = READ_ONCE(dev->audio_mute);
	vol = min_t(u32, READ_ONCE(dev->audio_volume), 100u);
	if (!muted && vol != 0 && vol != 100)
		gain_q10 = (vol * 1024) / 100;
	dev->audio_alsa_bytes += push_len;
	dst = ss->runtime->dma_area;
	while (push_len) {
		size_t chunk = min_t(size_t, push_len,
				     pcm->buffer_bytes - pcm->hw_ptr);

		if (muted || vol == 0)
			memset(dst + pcm->hw_ptr, 0, chunk);
		else if (vol == 100)
			memcpy(dst + pcm->hw_ptr, src, chunk);
		else
			mz0380_audio_copy_scaled(dst + pcm->hw_ptr, src, chunk,
						 gain_q10);
		src += chunk;
		push_len -= chunk;
		pcm->hw_ptr = (pcm->hw_ptr + chunk) % pcm->buffer_bytes;
		pcm->period_pos += chunk;
	}
	if (pcm->period_pos >= pcm->period_bytes) {
		pcm->period_pos %= pcm->period_bytes;
		elapsed = true;
	}
	spin_unlock_irqrestore(&pcm->lock, flags);

	if (elapsed) {
		dev->audio_alsa_periods++;
		snd_pcm_period_elapsed(ss);
	}
}

int mz0380_audio_register(struct mz0380_dev *dev)
{
	struct snd_card *card;
	struct snd_pcm *pcm_dev;
	struct mz0380_pcm *pcm;
	unsigned int i;
	int ret;

	if (dev->audio_registered)
		return 0;
	if (!dev->audio_capable)
		return -ENODEV;

	ret = snd_card_new(&dev->pci->dev, SNDRV_DEFAULT_IDX1, "mz0380",
			   THIS_MODULE, sizeof(*pcm), &card);
	if (ret)
		return ret;

	pcm = card->private_data;
	pcm->card = card;
	pcm->dev = dev;
	pcm->channels = 2;
	card->private_free = mz0380_pcm_private_free;
	spin_lock_init(&pcm->lock);
	INIT_WORK(&dev->audio_wake_work, mz0380_audio_wake_work_fn);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	hrtimer_setup(&pcm->silence_timer, mz0380_silence_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
#else
	hrtimer_init(&pcm->silence_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	pcm->silence_timer.function = mz0380_silence_timer_fn;
#endif
	pcm->interleave_buf = kzalloc(MZ0380_AUDIO_SLOT_SIZE_8CH, GFP_KERNEL);
	if (!pcm->interleave_buf) {
		ret = -ENOMEM;
		goto fail_card;
	}

	strscpy(card->driver, "mz0380", sizeof(card->driver));
	strscpy(card->shortname, "HD60 Pro HDMI", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "%s on %s", mz0380_boards[dev->board].name,
		 pci_name(dev->pci));

	ret = snd_pcm_new(card, "HD60 Pro HDMI", 0, 0, 1, &pcm_dev);
	if (ret)
		goto fail_card;
	pcm->pcm = pcm_dev;
	pcm_dev->private_data = dev;
	pcm_dev->info_flags = 0;
	strscpy(pcm_dev->name, "HD60 Pro HDMI", sizeof(pcm_dev->name));
	snd_pcm_set_ops(pcm_dev, SNDRV_PCM_STREAM_CAPTURE, &mz0380_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm_dev, SNDRV_DMA_TYPE_VMALLOC, NULL,
				       0, 256 * 1024);

	for (i = 0; i < ARRAY_SIZE(mz0380_mixer_ctls); i++) {
		ret = snd_ctl_add(card,
				  snd_ctl_new1(&mz0380_mixer_ctls[i], pcm));
		if (ret)
			goto fail_card;
	}

	dev->snd_pcm = pcm;
	ret = snd_card_register(card);
	if (ret)
		goto fail_card;

	dev->snd_card = card;
	dev->audio_registered = true;
	pr_info("%s: ALSA card '%s' registered\n", dev->name, card->shortname);
	return 0;

fail_card:
	dev->snd_pcm = NULL;
	hrtimer_cancel(&pcm->silence_timer);
	snd_card_free(card);
	return ret;
}

void mz0380_audio_unregister(struct mz0380_dev *dev)
{
	struct snd_card *card;

	if (!dev->audio_registered)
		return;

	WRITE_ONCE(dev->snd_pcm, NULL);

	card = dev->snd_card;
	if (card) {
		struct mz0380_pcm *pcm = card->private_data;
		unsigned long flags;

		spin_lock_irqsave(&pcm->lock, flags);
		pcm->running = false;
		pcm->dev = NULL;
		spin_unlock_irqrestore(&pcm->lock, flags);
		hrtimer_cancel(&pcm->silence_timer);
	}

	cancel_work_sync(&dev->audio_wake_work);
	if (dev->irq_requested)
		flush_work(&dev->audio_work);

	if (card) {
		snd_card_free_when_closed(card);
		dev->snd_card = NULL;
	}
	dev->audio_registered = false;
}

#endif /* CONFIG_SND */
