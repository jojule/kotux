// SPDX-License-Identifier: GPL-2.0-only
// One duplex PCM. The app clocks both directions by acknowledging one
// period at a time. Opening/probing a device does not activate audio.
#include <sound/core.h>
#include <sound/pcm.h>

static struct snd_pcm *kotux_pcm;
static atomic64_t kotux_audio_next = ATOMIC64_INIT(0);
static struct kotux_audio_stream {
	struct kotux_service_token key;
	snd_pcm_uframes_t pos;
	u64 id;
	bool active;
} kotux_audio[2];

static const struct snd_pcm_hardware kotux_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = KOTUX_AUDIO_RATE, .rate_max = KOTUX_AUDIO_RATE,
	.channels_min = 2, .channels_max = 2,
	.buffer_bytes_max = 65536,
	.period_bytes_min = KOTUX_AUDIO_MIN_BYTES,
	.period_bytes_max = KOTUX_AUDIO_MAX_BYTES,
	.periods_min = 2, .periods_max = 32,
};

static int kotux_pcm_open(struct snd_pcm_substream *sub)
{
	sub->runtime->hw = kotux_hw;
	return snd_pcm_hw_constraint_integer(sub->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
}

static int kotux_pcm_close(struct snd_pcm_substream *sub) { return 0; }

static int kotux_pcm_prepare(struct snd_pcm_substream *sub)
{
	// Cold audio session activation can outlast the normal stall budget.
	// This bounds a blocking ALSA wait without changing the period size.
	sub->wait_time = 5000;
	kotux_audio[sub->stream].pos = 0;
	return 0;
}

static snd_pcm_uframes_t kotux_pcm_pointer(struct snd_pcm_substream *sub)
{
	return kotux_audio[sub->stream].pos;
}

// Under the ALSA stream lock. Integral periods never straddle the ring.
static int kotux_audio_send(struct snd_pcm_substream *sub, bool silence)
{
	static const u8 quiet[KOTUX_AUDIO_MAX_BYTES];
	struct kotux_audio_stream *s = &kotux_audio[sub->stream];
	struct snd_pcm_runtime *r = sub->runtime;
	bool input = sub->stream == SNDRV_PCM_STREAM_CAPTURE;
	unsigned n = frames_to_bytes(r, r->period_size);
	const void *samples;
	if (s->pos + r->period_size > r->buffer_size || n > KOTUX_AUDIO_MAX_BYTES)
		return -EINVAL;
	samples = silence ? quiet : r->dma_area + frames_to_bytes(r, s->pos);
	return kotux_service_submit(KOTUX_AUDIO, input ? KOTUX_AUDIO_RECORD : KOTUX_AUDIO_PLAY,
		s->id, input ? NULL : samples,
		input ? 0 : n, input ? n : 0, &s->key) == 1 ? 0 : -EIO;
}

static int kotux_pcm_trigger(struct snd_pcm_substream *sub, int cmd)
{
	struct kotux_audio_stream *s = &kotux_audio[sub->stream];
	if (cmd != SNDRV_PCM_TRIGGER_START && cmd != SNDRV_PCM_TRIGGER_STOP)
		return -EINVAL;
	if (s->key.id) {
		kotux_service_collect(s->key, NULL, NULL, 1);
		s->key = (struct kotux_service_token){};
	}
	if (cmd == SNDRV_PCM_TRIGGER_START) {
		s->id = atomic64_inc_return(&kotux_audio_next);
		s->active = !kotux_audio_send(sub, false);
		return s->active ? 0 : -EIO;
	}
	s->active = false;
	kotux_service_submit(KOTUX_AUDIO, KOTUX_AUDIO_STOP, s->id, NULL, 0, 0, &s->key);
	return 0;
}

static const struct snd_pcm_ops kotux_pcm_ops = {
	.open = kotux_pcm_open, .close = kotux_pcm_close, .ioctl = snd_pcm_lib_ioctl,
	.prepare = kotux_pcm_prepare, .trigger = kotux_pcm_trigger, .pointer = kotux_pcm_pointer,
};

// If a descheduled client has already been woken, leave the last
// period pending. Drop fresh input or play silence instead of forcing
// an XRUN and a new microphone request. Always advance for drain and
// full-buffer waits.
static bool kotux_audio_wait(struct snd_pcm_runtime *r, bool capture)
{
	snd_pcm_uframes_t avail, wake;
	if (r->state != SNDRV_PCM_STATE_RUNNING || r->stop_threshold != r->buffer_size)
		return false;
	avail = capture ? snd_pcm_capture_avail(r) : snd_pcm_playback_avail(r);
	wake = r->twake ?: READ_ONCE(r->control->avail_min);
	return avail >= wake && avail >= r->buffer_size - r->period_size;
}

static void kotux_audio_complete(struct snd_pcm_substream *sub)
{
	struct kotux_audio_stream *s = &kotux_audio[sub->stream];
	struct snd_pcm_runtime *r = sub->runtime;
	bool capture = sub->stream == SNDRV_PCM_STREAM_CAPTURE;
	bool waiting;
	unsigned n = 0, expected = 0;
	void *dst = NULL;
	int rc;
	if (!s->key.id || !kotux_service_ready(s->key))
		return;
	waiting = s->active && kotux_audio_wait(r, capture);
	if (s->active && capture) {
		n = expected = frames_to_bytes(r, r->period_size);
		if (!waiting) {
			dst = r->dma_area + frames_to_bytes(r, s->pos);
			machine_ram_output(dst, n);
		}
	}
	rc = kotux_service_collect(s->key, dst, &n, 0);
	s->key = (struct kotux_service_token){};
	if (!s->active)
		return; // acknowledgement of STOP after close
	if (rc != 1 || n != expected)
		goto lost;
	// Once the device responds, tolerate short guest saves as before.
	sub->wait_time = 1000;
	if (waiting) {
		if (!kotux_audio_send(sub, !capture))
			return;
		goto lost;
	}
	s->pos += r->period_size;
	if (s->pos == r->buffer_size)
		s->pos = 0;
	snd_pcm_period_elapsed_under_stream_lock(sub);
	if (!s->active || !kotux_audio_send(sub, false))
		return;
lost:
	// Denial or a replaced provider must not replay samples after restore.
	snd_pcm_stop(sub, SNDRV_PCM_STATE_DISCONNECTED);
}

static void kotux_audio_pump(void)
{
	struct snd_pcm *pcm = READ_ONCE(kotux_pcm);
	int i;
	if (!pcm)
		return;
	for (i = 0; i < 2; i++) {
		struct snd_pcm_substream *sub = pcm->streams[i].substream;
		unsigned long flags;
		snd_pcm_stream_lock_irqsave(sub, flags);
		kotux_audio_complete(sub);
		snd_pcm_stream_unlock_irqrestore(sub, flags);
	}
}

static int __init kotux_audio_init(void)
{
	struct faux_device *parent = faux_device_create("kotux-audio", NULL, NULL);
	struct snd_card *card;
	struct snd_pcm *pcm;
	int rc;
	if (!parent)
		return -ENOMEM;
	rc = snd_card_new(&parent->dev, 0, "Kotux", THIS_MODULE, 0, &card);
	if (rc < 0)
		goto out;
	strscpy(card->driver, "Kotux");
	strscpy(card->shortname, "Kotux");
	strscpy(card->longname, "Kotux Audio");
	rc = snd_pcm_new(card, "Kotux", 0, 1, 1, &pcm);
	if (rc < 0)
		goto free;
	strscpy(pcm->name, "Kotux Audio");
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &kotux_pcm_ops);
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &kotux_pcm_ops);
	rc = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_CONTINUOUS, NULL, 0, 65536);
	if (rc < 0)
		goto free;
	rc = snd_card_register(card);
	if (!rc) {
		WRITE_ONCE(kotux_pcm, pcm);
		return 0;
	}
free:
	snd_card_free(card);
out:
	faux_device_destroy(parent);
	return rc;
}
