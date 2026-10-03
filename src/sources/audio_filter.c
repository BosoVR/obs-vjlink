#include "audio_filter.h"
#include "vjlink_context.h"
#include "audio/audio_engine.h"
#include <obs-module.h>

/*
 * VJLink Audio Analyzer Filter
 *
 * Attaches to any audio source (Desktop Audio, Mic, Media Source).
 * Feeds PCM audio to the audio engine for FFT and BPM detection via
 * the standard filter_audio callback.
 *
 * IMPORTANT: filter_audio is the ONLY analysis feed. Do not also
 * register an obs_source_add_audio_capture_callback - both paths fire
 * for filtered sources and would push every sample into the engine
 * twice (corrupting onsets, band history speed and BPM detection).
 *
 * The filter passes audio through unchanged (no modification).
 */

struct vjlink_audio_filter_data {
	obs_source_t                *source;
	struct vjlink_audio_engine  *engine;
	bool                         bpm_enabled;
};

static const char *vjlink_audio_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("VJLinkAudioFilter");
}

static void *vjlink_audio_filter_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);

	struct vjlink_audio_filter_data *filter = calloc(1, sizeof(*filter));
	if (!filter)
		return NULL;

	filter->source = source;
	filter->bpm_enabled = true;

	/* Get sample rate from OBS audio info */
	struct obs_audio_info oai;
	uint32_t sample_rate = VJLINK_SAMPLE_RATE;
	if (obs_get_audio_info(&oai))
		sample_rate = oai.samples_per_sec;

	/* Create audio engine */
	filter->engine = vjlink_audio_engine_create(sample_rate);
	if (!filter->engine) {
		blog(LOG_ERROR, "[VJLink] Failed to create audio engine");
		free(filter);
		return NULL;
	}

	/* The engine that drives the analysis exposes its BPM detector for
	 * TapBPM itself (see process_hop ownership), so a second filter on
	 * another source no longer steals it. */

	blog(LOG_INFO, "[VJLink] Audio filter created");
	return filter;
}

static void vjlink_audio_filter_destroy(void *data)
{
	struct vjlink_audio_filter_data *filter = data;
	if (!filter)
		return;

	/* Detach the BPM detector before destroying the engine */
	struct vjlink_context *ctx = vjlink_get_context();
	if (ctx->active_bpm_detector &&
	    ctx->active_bpm_detector == vjlink_audio_engine_get_bpm_detector(filter->engine))
		ctx->active_bpm_detector = NULL;

	/* Null out engine pointer first to prevent filter_audio from using it */
	struct vjlink_audio_engine *engine = filter->engine;
	filter->engine = NULL;

	if (engine)
		vjlink_audio_engine_destroy(engine);

	/* Reset global audio state */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		ctx->bands[i] = 0.0f;
		ctx->bands_peak[i] = 0.0f;
		ctx->bands_raw[i] = 0.0f;
		ctx->chronotensity[i] = 0.0f;
	}
	ctx->onset_strength = 0.0f;
	ctx->rms = 0.0f;
	ctx->bpm = 0.0f;
	ctx->beat_phase = 0.0f;
	ctx->audio_hop_hz = 0.0f;
	for (int i = 0; i < VJLINK_SPECTRUM_BINS; i++)
		ctx->spectrum[i] = 0.0f;
	ctx->beat_confidence = 0.0f;

	free(filter);
	blog(LOG_INFO, "[VJLink] Audio filter destroyed");
}

static void vjlink_audio_filter_update(void *data, obs_data_t *settings)
{
	struct vjlink_audio_filter_data *filter = data;
	if (!filter || !filter->engine)
		return;

	filter->bpm_enabled = obs_data_get_bool(settings, "bpm_enabled");

	float gains[VJLINK_NUM_BANDS];
	gains[VJLINK_BAND_BASS]    = (float)obs_data_get_double(settings, "bass_gain");
	gains[VJLINK_BAND_LOWMID]  = (float)obs_data_get_double(settings, "lowmid_gain");
	gains[VJLINK_BAND_HIGHMID] = (float)obs_data_get_double(settings, "highmid_gain");
	gains[VJLINK_BAND_TREBLE]  = (float)obs_data_get_double(settings, "treble_gain");

	vjlink_audio_engine_set_band_gains(filter->engine, gains);
	vjlink_audio_engine_set_bpm_enabled(filter->engine, filter->bpm_enabled);
}

static obs_properties_t *vjlink_audio_filter_properties(void *data)
{
	UNUSED_PARAMETER(data);

	obs_properties_t *props = obs_properties_create();

	obs_properties_add_bool(props, "bpm_enabled",
		obs_module_text("VJLinkAudioFilter.BPMEnabled"));

	/* Per-band gain controls */
	obs_properties_t *gain_group = obs_properties_create();
	obs_properties_add_float_slider(gain_group, "bass_gain",
		obs_module_text("VJLinkAudioFilter.BassGain"),
		0.0, 4.0, 0.1);
	obs_properties_add_float_slider(gain_group, "lowmid_gain",
		obs_module_text("VJLinkAudioFilter.LowMidGain"),
		0.0, 4.0, 0.1);
	obs_properties_add_float_slider(gain_group, "highmid_gain",
		obs_module_text("VJLinkAudioFilter.HighMidGain"),
		0.0, 4.0, 0.1);
	obs_properties_add_float_slider(gain_group, "treble_gain",
		obs_module_text("VJLinkAudioFilter.TrebleGain"),
		0.0, 4.0, 0.1);
	obs_properties_add_group(props, "band_gains",
		"Band Gains", OBS_GROUP_NORMAL, gain_group);

	return props;
}

static void vjlink_audio_filter_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, "bpm_enabled", true);
	obs_data_set_default_double(settings, "bass_gain", 1.0);
	obs_data_set_default_double(settings, "lowmid_gain", 1.0);
	obs_data_set_default_double(settings, "highmid_gain", 1.0);
	obs_data_set_default_double(settings, "treble_gain", 1.0);
}

/*
 * The only analysis feed: OBS calls this on its audio thread for every
 * frame that passes through the filter chain. Audio is mixed to mono,
 * fed to the engine and passed through unchanged.
 */
static struct obs_audio_data *vjlink_audio_filter_audio(void *data,
                                                        struct obs_audio_data *audio)
{
	struct vjlink_audio_filter_data *filter = data;

	if (!filter->engine || !audio || audio->frames == 0)
		return audio;

	uint32_t frames = audio->frames;
	uint32_t channels = 0;

	/* Channel count of the OBS audio output (planar float). Counting
	 * non-NULL planes relied on unused planes being NULL. */
	size_t out_channels = audio_output_get_channels(obs_get_audio());
	if (out_channels > MAX_AV_PLANES)
		out_channels = MAX_AV_PLANES;
	for (size_t c = 0; c < out_channels; c++) {
		if (!audio->data[c])
			break;
		channels++;
	}

	if (channels == 0)
		return audio;

	/* Mix to mono. OBS packets are 1024 frames: use a stack buffer and
	 * only fall back to the heap for unusually large packets (no
	 * allocation on the audio thread per packet). */
	float stack_buf[2048];
	float *mono_buf = frames <= 2048 ? stack_buf : malloc(frames * sizeof(float));
	if (!mono_buf)
		return audio;

	for (uint32_t f = 0; f < frames; f++) {
		float sum = 0.0f;
		for (uint32_t c = 0; c < channels; c++) {
			const float *ch_data = (const float *)audio->data[c];
			sum += ch_data[f];
		}
		mono_buf[f] = sum / (float)channels;
	}

	/* Feed mono audio to engine */
	vjlink_audio_engine_process(filter->engine, mono_buf, frames, 1);

	if (mono_buf != stack_buf)
		free(mono_buf);
	return audio;
}

struct obs_source_info vjlink_audio_filter_info = {
	.id             = "vjlink_audio_filter",
	.type           = OBS_SOURCE_TYPE_FILTER,
	.output_flags   = OBS_SOURCE_AUDIO,
	.get_name       = vjlink_audio_filter_name,
	.create         = vjlink_audio_filter_create,
	.destroy        = vjlink_audio_filter_destroy,
	.update         = vjlink_audio_filter_update,
	.get_properties = vjlink_audio_filter_properties,
	.get_defaults   = vjlink_audio_filter_defaults,
	.filter_audio   = vjlink_audio_filter_audio,
};
