#include "vjlink_context.h"
#include "rendering/strobe_limiter.h"
#include "audio/band_edges.h"
#include <string.h>
#include <math.h>
#include <obs-module.h>
#include <util/platform.h>

#ifdef _WIN32
#include <windows.h>
#define ATOMIC_SWAP(ptr, val) InterlockedExchange((volatile LONG *)(ptr), (LONG)(val))
#define ATOMIC_READ(ptr)      InterlockedCompareExchange((volatile LONG *)(ptr), 0, 0)
#else
#define ATOMIC_SWAP(ptr, val) __sync_lock_test_and_set(ptr, val)
#define ATOMIC_READ(ptr)      __sync_add_and_fetch(ptr, 0)
#endif

static struct vjlink_context g_vjlink_ctx;

struct vjlink_context *vjlink_get_context(void)
{
	return &g_vjlink_ctx;
}

bool vjlink_context_init(void)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;

	if (ctx->initialized)
		return true;

	memset(ctx, 0, sizeof(*ctx));

	if (pthread_mutex_init(&ctx->mutex, NULL) != 0) {
		blog(LOG_ERROR, "[VJLink] Failed to init mutex");
		return false;
	}

	ctx->audio_write_idx = 0;
	ctx->compositor_width = 1920;
	ctx->compositor_height = 1080;
	ctx->elapsed_time = 0.0f;
	for (int i = 0; i < 4; i++)
		ctx->band_sensitivity[i] = 1.0f;
	ctx->audio_master_gain = 1.0f;
	ctx->audio_fall_rate = 0.08f;
	ctx->audio_attack_rate = 0.65f;
	ctx->audio_release_rate = 0.22f;
	ctx->audio_raw_mix = 0.25f;
	ctx->kick_onset_threshold = 0.05f;
	ctx->snare_onset_threshold = 0.04f;
	ctx->hat_onset_threshold = 0.04f;
	ctx->onset_boost = 1.0f;
	ctx->beat_gate_beats = 2.0f;
	ctx->beat_active = 0.0f;
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++)
		ctx->band_edges_hz[i] = VJLINK_BAND_EDGES_DEFAULT[i];
	ctx->band_edges_version = 0;
	ctx->audio_sample_rate = 48000.0f;
	ctx->band_fx_master_on = true;
	ctx->band_fx_mute_mask = 0;
	ctx->band_fx_solo = -1;
	for (int i = 0; i < 4; i++)
		ctx->band_fx_test_until_ns[i] = 0;
	ctx->audio_auto_level = true;
	ctx->peak_decay_rate = 0.995f;
	strncpy(ctx->audio_response_profile, "balanced",
	        sizeof(ctx->audio_response_profile) - 1);
	ctx->palette_id = 0;
	ctx->macro_energy = 0.5f;
	ctx->macro_chaos = 0.0f;
	ctx->macro_speed = 0.5f;
	ctx->macro_color = 0.5f;
	ctx->macro_react = 0.5f;  /* effects react as designed */
	ctx->strobe_safety_max = 1.0f;
	ctx->strobe_rate_limit_hz = 0.0f; /* strobe rate limiter OFF by default */
	vjlink_manual_bpm_mailbox_init(&ctx->manual_bpm_mailbox);
	ctx->pad_trigger = 0.0f;
	ctx->pad_velocity = 0.0f;
	ctx->pad_index = -1;
	ctx->pending_effect_quantize = 0;
	ctx->pending_effect_beat_anchor = 0;
	ctx->shader_error_write = 0;
	ctx->shader_error_count = 0;
	for (int i = 0; i < 8; i++) ctx->shader_errors[i][0] = '\0';
	ctx->initialized = true;

	blog(LOG_INFO, "[VJLink] Context initialized");
	return true;
}

void vjlink_context_shutdown(void)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;

	if (!ctx->initialized)
		return;

	/*
	 * During obs_shutdown -> free_module, the graphics subsystem may
	 * already be torn down. OBS cleans up all GPU resources automatically,
	 * so we just NULL our pointers to avoid double-free crashes.
	 */
	ctx->audio_texture = NULL;
	ctx->audio_texture_created = false;
	ctx->compositor_output = NULL;

	pthread_mutex_destroy(&ctx->mutex);
	ctx->initialized = false;

	blog(LOG_INFO, "[VJLink] Context shutdown");
}

void vjlink_audio_buffer_swap(void)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	long current = ATOMIC_READ(&ctx->audio_write_idx);
	ATOMIC_SWAP(&ctx->audio_write_idx, 1 - current);
}

float *vjlink_audio_buffer_read(void)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	long write_idx = ATOMIC_READ(&ctx->audio_write_idx);
	/* Read from the buffer NOT being written to */
	return ctx->audio_cpu_buffer[1 - write_idx];
}

void vjlink_check_gpu_caps(void)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;

	if (ctx->gpu_checked)
		return;

	ctx->gpu_checked = true;
	ctx->gpu_quality = VJLINK_GPU_HIGH;
	ctx->gpu_supports_float_tex = false;

	/* Test float texture support by creating a small RGBA32F texture */
	gs_texture_t *test = gs_texture_create(4, 4, GS_RGBA32F, 1, NULL, 0);
	if (test) {
		gs_texture_destroy(test);
		ctx->gpu_supports_float_tex = true;
		blog(LOG_INFO, "[VJLink] GPU supports RGBA32F textures");
	} else {
		ctx->gpu_supports_float_tex = false;
		ctx->gpu_quality = VJLINK_GPU_LOW;
		blog(LOG_WARNING, "[VJLink] GPU does NOT support RGBA32F - "
		     "using reduced quality mode");
	}

	/* Log GPU info from OBS graphics subsystem */
	const char *renderer = gs_get_device_name();
	if (renderer) {
		blog(LOG_INFO, "[VJLink] GPU: %s", renderer);

		/* Heuristic: detect low-end GPUs by name */
		if (strstr(renderer, "Intel HD") ||
		    strstr(renderer, "Intel UHD") ||
		    strstr(renderer, "Intel(R) HD") ||
		    strstr(renderer, "Intel(R) UHD")) {
			if (ctx->gpu_quality > VJLINK_GPU_LOW)
				ctx->gpu_quality = VJLINK_GPU_MEDIUM;
			blog(LOG_INFO, "[VJLink] Intel integrated GPU detected "
			     "- using medium quality");
		}
	}

	blog(LOG_INFO, "[VJLink] GPU quality level: %s",
	     ctx->gpu_quality == VJLINK_GPU_HIGH ? "High" :
	     ctx->gpu_quality == VJLINK_GPU_MEDIUM ? "Medium" : "Low");
}

void vjlink_audio_watchdog(float seconds)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	uint64_t last = ctx->audio_last_ns;
	uint64_t now = os_gettime_ns();

	if (last && now - last < 300000000ULL)
		return;
	if (seconds <= 0.0f || seconds > 1.0f)
		seconds = 1.0f / 60.0f;

	/* ~0.15 s time constant, frame-rate independent */
	float k = expf(-seconds / 0.15f);
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		ctx->bands[i] *= k;
		ctx->bands_peak[i] *= k;
		ctx->bands_raw[i] *= k;
	}
	for (int i = 0; i < VJLINK_SPECTRUM_BINS; i++)
		ctx->spectrum[i] *= k;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++)
		ctx->bands_norm[i] *= k;
	ctx->beat_pulse *= k;
	ctx->energy *= k;
	ctx->drop *= k;
	ctx->energy_trend *= k;
	ctx->rms *= k;
	ctx->onset_strength *= k;
	ctx->kick_onset *= k;
	ctx->snare_onset *= k;
	ctx->hat_onset *= k;
	ctx->audio_hop_hz = 0.0f;

	/* No beat without audio: stop beat-synced pulsing after 2 s */
	if (!last || now - last > 2000000000ULL) {
		ctx->bpm = 0.0f;
		ctx->beat_confidence = 0.0f;
	}
}

void vjlink_tick_time(float seconds)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;

	/* Every compositor source ticks; advance the shared clock only once
	 * per OBS frame or time runs N times faster with N sources. */
	uint64_t frame_ts = obs_get_video_frame_time();
	if (frame_ts && frame_ts == ctx->last_tick_frame_ts)
		return;
	ctx->last_tick_frame_ts = frame_ts;

	vjlink_audio_watchdog(seconds);

	if (seconds > 0.0f && seconds < 1.0f) {
		ctx->elapsed_time_d += (double)seconds;
		ctx->elapsed_time = (float)ctx->elapsed_time_d;

		/* SPEED macro: 0 -> 0.25x, 0.5 -> 1x, 1 -> 4x */
		float s = ctx->macro_speed;
		if (s < 0.0f) s = 0.0f;
		if (s > 1.0f) s = 1.0f;
		double mult = pow(4.0, (double)(s * 2.0f - 1.0f));
		ctx->fx_time_d += (double)seconds * mult;
		ctx->fx_time = (float)ctx->fx_time_d;
	}
}

void vjlink_context_log_shader_error(const char *msg)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	if (!ctx->initialized || !msg) return;
	int idx = ctx->shader_error_write & 7;
	strncpy(ctx->shader_errors[idx], msg, 255);
	ctx->shader_errors[idx][255] = '\0';
	ctx->shader_error_write = (ctx->shader_error_write + 1) & 7;
	ctx->shader_error_count++;
}

bool vjlink_queue_param(int chain_index, const char *name, float value)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	bool ok = false;

	if (!ctx->initialized || !name || !*name)
		return false;

	pthread_mutex_lock(&ctx->mutex);
	int count = ctx->pending_param_count;
	for (int i = 0; i < count; i++) {
		if (ctx->pending_params[i].chain_index == chain_index &&
		    strcmp(ctx->pending_params[i].name, name) == 0) {
			ctx->pending_params[i].value = value;
			ok = true;
			break;
		}
	}
	if (!ok && count < VJLINK_MAX_PENDING_PARAMS) {
		strncpy(ctx->pending_params[count].name, name,
		        sizeof(ctx->pending_params[count].name) - 1);
		ctx->pending_params[count].name[
			sizeof(ctx->pending_params[count].name) - 1] = '\0';
		ctx->pending_params[count].value = value;
		ctx->pending_params[count].chain_index = chain_index;
		ctx->pending_param_count = count + 1;
		ok = true;
	}
	pthread_mutex_unlock(&ctx->mutex);
	return ok;
}

void vjlink_queue_prewarm(const char *effect_id)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	if (!ctx->initialized || !effect_id || !*effect_id)
		return;

	pthread_mutex_lock(&ctx->mutex);
	bool dup = false;
	for (int i = 0; i < ctx->prewarm_count; i++) {
		if (strcmp(ctx->prewarm_ids[i], effect_id) == 0) {
			dup = true;
			break;
		}
	}
	if (!dup && ctx->prewarm_count < VJLINK_PREWARM_MAX) {
		strncpy(ctx->prewarm_ids[ctx->prewarm_count], effect_id, 63);
		ctx->prewarm_ids[ctx->prewarm_count][63] = '\0';
		ctx->prewarm_count++;
	}
	pthread_mutex_unlock(&ctx->mutex);
}

float vjlink_strobe_limit_rate(const char *param_name, float value)
{
	struct vjlink_context *ctx = &g_vjlink_ctx;
	float limit = ctx->strobe_rate_limit_hz;
	float limited = value;
	vjlink_strobe_store_requested(limit, param_name, value,
				      NULL, &limited);

	if (limited != value) {
			blog(LOG_INFO,
			     "[VJLink] Strobe rate limiter: '%s' %.2f Hz -> %.2f Hz",
			     param_name, value, limited);
	}
	return limited;
}
