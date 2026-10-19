#include "websocket_handler.h"
#include "hotkey_manager.h"
#include "vjlink_context.h"
#include "presets/preset_manager.h"
#include "presets/param_animator.h"
#include "rendering/band_effects.h"
#include "rendering/effect_system.h"
#include "controls/source_trigger.h"
#include "controls/osc_sender.h"
#include "rendering/media_layer.h"
#include "state/vjlink_state.h"
#include "audio/band_edges.h"
#include "presets/cjson/cJSON.h"
#include <obs-module.h>
#include <util/platform.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

/*
 * VJLink WebSocket Handler
 *
 * Uses the obs-websocket vendor API to register custom request types.
 * The vendor API was introduced in obs-websocket v5 (OBS 28+).
 *
 * External clients connect via obs-websocket and send vendor requests:
 *   { "requestType": "CallVendorRequest",
 *     "requestData": {
 *       "vendorName": "obs-vjlink",
 *       "requestType": "SetPreset",
 *       "requestData": { "preset_name": "Neon Tunnel" }
 *     }
 *   }
 */

/*
 * obs-websocket vendor API
 *
 * obs-websocket v5 (OBS 28+) has its OWN proc handler, separate from the
 * global OBS proc handler. We must first fetch it via
 * "obs_websocket_api_get_ph" on the global handler, then use the returned
 * proc handler for all vendor operations.
 */

typedef void (*ws_request_cb_fn)(obs_data_t *, obs_data_t *, void *);

struct ws_request_callback {
	ws_request_cb_fn callback;
	void *priv_data;
};

static void *g_vendor = NULL;
static bool g_ws_available = false;
static proc_handler_t *g_ws_ph = NULL;

static proc_handler_t *get_ws_proc_handler(void)
{
	if (g_ws_ph)
		return g_ws_ph;

	proc_handler_t *global_ph = obs_get_proc_handler();
	if (!global_ph)
		return NULL;

	calldata_t cd = {0};
	if (!proc_handler_call(global_ph, "obs_websocket_api_get_ph", &cd)) {
		calldata_free(&cd);
		return NULL;
	}
	g_ws_ph = (proc_handler_t *)calldata_ptr(&cd, "ph");
	calldata_free(&cd);
	return g_ws_ph;
}

static void *vendor_register(const char *name)
{
	proc_handler_t *ph = get_ws_proc_handler();
	if (!ph)
		return NULL;

	calldata_t cd = {0};
	calldata_set_string(&cd, "name", name);
	proc_handler_call(ph, "vendor_register", &cd);
	void *vendor = calldata_ptr(&cd, "vendor");
	calldata_free(&cd);
	return vendor;
}

static bool vendor_request_register(void *vendor, const char *type,
	ws_request_cb_fn cb, void *priv)
{
	proc_handler_t *ph = get_ws_proc_handler();
	if (!ph)
		return false;

	struct ws_request_callback cb_data = {cb, priv};

	calldata_t cd = {0};
	calldata_set_ptr(&cd, "vendor", vendor);
	calldata_set_string(&cd, "type", type);
	calldata_set_ptr(&cd, "callback", &cb_data);

	proc_handler_call(ph, "vendor_request_register", &cd);
	bool success = calldata_bool(&cd, "success");
	calldata_free(&cd);
	return success;
}

static void vendor_request_unregister(void *vendor, const char *type)
{
	proc_handler_t *ph = get_ws_proc_handler();
	if (!ph)
		return;

	calldata_t cd = {0};
	calldata_set_ptr(&cd, "vendor", vendor);
	calldata_set_string(&cd, "type", type);
	proc_handler_call(ph, "vendor_request_unregister", &cd);
	calldata_free(&cd);
}

/* --- Request Handlers --- */

static void handle_set_preset(obs_data_t *request_data,
                               obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	const char *name = obs_data_get_string(request_data, "preset_name");

	if (!name || !*name) {
		/* Empty name = clear preset/effect */
		ctx->pending_effect[0] = '\0';
		ctx->effect_pending = true;
		ctx->active_preset_index = -1;
		vjlink_preset_set_index(-1); /* Clear hotkey index too */
		vjlink_animator_clear();
		obs_data_set_bool(response_data, "success", true);
		blog(LOG_INFO, "[VJLink] WebSocket: preset/effect cleared");
		return;
	}

	/* Resolve by display name or id and apply the full preset chain
	 * (all layers, blend modes and params) via the hotkey index so
	 * Next/Prev continue from here and GetState reports it. */
	int found = -1;
	uint32_t count = vjlink_preset_get_count();
	for (uint32_t i = 0; i < count; i++) {
		struct vjlink_preset *p = vjlink_preset_get(i);
		if (p && (strcmp(p->name, name) == 0 || strcmp(p->id, name) == 0)) {
			found = (int)i;
			break;
		}
	}

	bool ok = found >= 0;
	if (ok) {
		vjlink_preset_set_index(found);
		blog(LOG_INFO,
		     "[VJLink] WebSocket: preset set to '%s'", name);
	} else {
		obs_data_set_string(response_data, "error", "Preset not found");
	}
	obs_data_set_bool(response_data, "success", ok);
	obs_data_set_int(response_data, "preset_index", found);
}

static void handle_set_effect_direct(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	const char *effect_id = obs_data_get_string(request_data, "effect_id");

	/* Optional quantize: 0=immediate, 1=next beat, 4=next bar, 8=next 2 bars */
	int quantize = 0;
	if (obs_data_has_user_value(request_data, "quantize")) {
		quantize = (int)obs_data_get_int(request_data, "quantize");
		if (quantize < 0) quantize = 0;
		if (quantize > 32) quantize = 32;
	}

	if (!effect_id || !*effect_id) {
		ctx->pending_effect[0] = '\0';
		ctx->effect_pending = true;
		ctx->pending_effect_quantize = quantize;
		ctx->pending_effect_beat_anchor = ctx->beat_count;
		ctx->pending_effect_since_ns = os_gettime_ns();
		ctx->active_preset_index = -1;
		vjlink_preset_set_index(-1);
		vjlink_animator_clear();
		obs_data_set_bool(response_data, "success", true);
		obs_data_set_int(response_data, "quantize", quantize);
		blog(LOG_INFO, "[VJLink] WebSocket: effect cleared (q=%d)", quantize);
		return;
	}

	strncpy(ctx->pending_effect, effect_id,
	        sizeof(ctx->pending_effect) - 1);
	ctx->effect_pending = true;
	ctx->pending_effect_quantize = quantize;
	ctx->pending_effect_beat_anchor = ctx->beat_count;
	ctx->pending_effect_since_ns = os_gettime_ns();
	ctx->active_preset_index = -1;
	vjlink_preset_set_index(-1);
	vjlink_animator_clear();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "quantize", quantize);
	blog(LOG_INFO, "[VJLink] WebSocket: effect '%s' (q=%d)", effect_id, quantize);
}

static void handle_set_param(obs_data_t *request_data,
                              obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	const char *param = obs_data_get_string(request_data, "param");
	double value = obs_data_get_double(request_data, "value");
	int chain_index = obs_data_has_user_value(request_data, "chain_index")
		? (int)obs_data_get_int(request_data, "chain_index") : 0;
	if (chain_index < 0)
		chain_index = 0;
	if (chain_index >= VJLINK_MAX_CHAIN)
		chain_index = VJLINK_MAX_CHAIN - 1;

	if (param && *param) {
		/*
		 * Queue the param change for the render thread.
		 * Can't call gs_effect_set_* from the websocket thread.
		 * Optional "chain_index" targets a stacked layer (default 0).
		 */
		/* A manual value takes over from a preset animation */
		vjlink_animator_manual_value(chain_index, param, (float)value);
		bool queued = vjlink_queue_param(chain_index, param, (float)value);
		obs_data_set_bool(response_data, "success", queued);
		obs_data_set_int(response_data, "chain_index", chain_index);
		if (!queued)
			obs_data_set_string(response_data, "error",
			                    "Param queue full");
	} else {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error",
		                    "Missing param name");
	}
}

/* Batch version of SetParam: { "params": [ { "param", "value",
 * "chain_index"? }, ... ] }. One round trip instead of one per value
 * (pads, profiles, text effects send dozens). */
static void handle_set_params(obs_data_t *request_data,
                              obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_array_t *arr = obs_data_get_array(request_data, "params");
	if (!arr) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'params' array");
		return;
	}

	size_t n = obs_data_array_count(arr);
	int queued = 0;
	for (size_t i = 0; i < n; i++) {
		obs_data_t *e = obs_data_array_item(arr, i);
		const char *param = obs_data_get_string(e, "param");
		int chain_index = (int)obs_data_get_int(e, "chain_index");
		if (param && *param && chain_index >= 0 && chain_index < VJLINK_MAX_CHAIN) {
			float v = (float)obs_data_get_double(e, "value");
			vjlink_animator_manual_value(chain_index, param, v);
			if (vjlink_queue_param(chain_index, param, v))
				queued++;
		}
		obs_data_release(e);
	}
	obs_data_array_release(arr);

	obs_data_set_bool(response_data, "success", queued == (int)n);
	obs_data_set_int(response_data, "queued", queued);
}

static void handle_next_preset(obs_data_t *request_data,
                                obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	vjlink_preset_next();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "preset_index",
	                 vjlink_get_current_preset_index());
}

static void handle_prev_preset(obs_data_t *request_data,
                                obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	vjlink_preset_prev();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "preset_index",
	                 vjlink_get_current_preset_index());
}

static void handle_tap_bpm(obs_data_t *request_data,
                             obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	vjlink_tap_beat();

	struct vjlink_context *ctx = vjlink_get_context();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_double(response_data, "bpm", (double)ctx->bpm);
}

static void handle_blackout(obs_data_t *request_data,
                              obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	vjlink_toggle_blackout();
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "blackout", vjlink_is_blackout());
}

/* AudioLink crossovers as edge0..edge4 (Hz). Plain number fields:
 * number arrays do not survive the obs_data round trip. */
static void set_band_edges_fields(obs_data_t *data, struct vjlink_context *ctx)
{
	char key[16];
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++) {
		snprintf(key, sizeof(key), "edge%d", i);
		obs_data_set_double(data, key, (double)ctx->band_edges_hz[i]);
	}
}

/* Band FX performance controls as plain fields: master (bool),
 * mute_mask (bits per band), solo (-1 = none) */
static void set_band_fx_control_fields(obs_data_t *data, struct vjlink_context *ctx)
{
	obs_data_set_bool(data, "master", ctx->band_fx_master_on);
	obs_data_set_int(data, "mute_mask", (long long)ctx->band_fx_mute_mask);
	obs_data_set_int(data, "solo", ctx->band_fx_solo);
}

static void handle_get_state(obs_data_t *request_data,
                               obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_double(response_data, "bpm", (double)ctx->bpm);
	obs_data_set_double(response_data, "beat_phase",
	                    (double)ctx->beat_phase);
	obs_data_set_double(response_data, "beat_confidence",
	                    (double)ctx->beat_confidence);
	obs_data_set_double(response_data, "band_bass",
	                    (double)ctx->bands[0]);
	obs_data_set_double(response_data, "band_lowmid",
	                    (double)ctx->bands[1]);
	obs_data_set_double(response_data, "band_highmid",
	                    (double)ctx->bands[2]);
	obs_data_set_double(response_data, "band_treble",
	                    (double)ctx->bands[3]);
	obs_data_set_double(response_data, "rms", (double)ctx->rms);
	obs_data_set_double(response_data, "onset_strength",
	                    (double)ctx->onset_strength);

	/* Chronotensity (AudioLink-style cumulative energy per band) */
	obs_data_set_double(response_data, "chrono_bass",
	                    (double)ctx->chronotensity[0]);
	obs_data_set_double(response_data, "chrono_lowmid",
	                    (double)ctx->chronotensity[1]);
	obs_data_set_double(response_data, "chrono_highmid",
	                    (double)ctx->chronotensity[2]);
	obs_data_set_double(response_data, "chrono_treble",
	                    (double)ctx->chronotensity[3]);

	obs_data_set_int(response_data, "preset_index",
	                 vjlink_get_current_preset_index());
	obs_data_set_string(response_data, "effect_id",
	                    ctx->active_effect_id);
	obs_data_set_bool(response_data, "blackout", vjlink_is_blackout());

	/* Band sensitivity */
	obs_data_set_double(response_data, "sens_bass",
	                    (double)ctx->band_sensitivity[0]);
	obs_data_set_double(response_data, "sens_lowmid",
	                    (double)ctx->band_sensitivity[1]);
	obs_data_set_double(response_data, "sens_highmid",
	                    (double)ctx->band_sensitivity[2]);
	obs_data_set_double(response_data, "sens_treble",
	                    (double)ctx->band_sensitivity[3]);
	obs_data_set_double(response_data, "audio_master_gain",
	                    (double)ctx->audio_master_gain);
	obs_data_set_double(response_data, "audio_fall_rate",
	                    (double)ctx->audio_fall_rate);
	obs_data_set_string(response_data, "audio_response_profile",
	                    ctx->audio_response_profile);
	obs_data_set_double(response_data, "audio_attack_rate",
	                    (double)ctx->audio_attack_rate);
	obs_data_set_double(response_data, "audio_release_rate",
	                    (double)ctx->audio_release_rate);
	obs_data_set_double(response_data, "audio_raw_mix",
	                    (double)ctx->audio_raw_mix);
	obs_data_set_double(response_data, "kick_onset_threshold",
	                    (double)ctx->kick_onset_threshold);
	obs_data_set_double(response_data, "snare_onset_threshold",
	                    (double)ctx->snare_onset_threshold);
	obs_data_set_double(response_data, "hat_onset_threshold",
	                    (double)ctx->hat_onset_threshold);
	obs_data_set_double(response_data, "onset_boost",
	                    (double)ctx->onset_boost);
	obs_data_set_double(response_data, "beat_gate_beats",
	                    (double)ctx->beat_gate_beats);
	obs_data_set_double(response_data, "beat_active",
	                    (double)ctx->beat_active);
	obs_data_set_double(response_data, "peak_decay_rate",
	                    (double)ctx->peak_decay_rate);
	obs_data_set_double(response_data, "elapsed_time",
	                    (double)ctx->elapsed_time);

	/* Higher-level audio features (see vjlink_context.h) */
	obs_data_set_bool(response_data, "audio_auto_level", ctx->audio_auto_level);
	obs_data_set_double(response_data, "beat_pulse", (double)ctx->beat_pulse);
	obs_data_set_double(response_data, "energy", (double)ctx->energy);
	obs_data_set_double(response_data, "brightness", (double)ctx->brightness);
	obs_data_set_double(response_data, "energy_trend", (double)ctx->energy_trend);
	obs_data_set_double(response_data, "drop", (double)ctx->drop);
	{
		static const char *nk[VJLINK_NUM_BANDS] = {
			"norm_bass", "norm_lowmid", "norm_highmid", "norm_treble"
		};
		for (int i = 0; i < VJLINK_NUM_BANDS; i++)
			obs_data_set_double(response_data, nk[i],
			                    (double)ctx->bands_norm[i]);
	}

	/* Pro audio + macro state */
	obs_data_set_double(response_data, "audio_master_gain",
	                    (double)ctx->audio_master_gain);
	obs_data_set_double(response_data, "audio_fall_rate",
	                    (double)ctx->audio_fall_rate);
	obs_data_set_int(response_data, "palette_id", ctx->palette_id);
	obs_data_set_double(response_data, "macro_energy", (double)ctx->macro_energy);
	obs_data_set_double(response_data, "macro_chaos", (double)ctx->macro_chaos);
	obs_data_set_double(response_data, "macro_speed", (double)ctx->macro_speed);
	obs_data_set_double(response_data, "macro_color", (double)ctx->macro_color);
	obs_data_set_double(response_data, "macro_react", (double)ctx->macro_react);
	obs_data_set_double(response_data, "strobe_safety", (double)ctx->strobe_safety_max);
	obs_data_set_double(response_data, "strobe_rate_limit", (double)ctx->strobe_rate_limit_hz);
	obs_data_set_double(response_data, "pad_trigger", (double)ctx->pad_trigger);
	obs_data_set_double(response_data, "pad_velocity", (double)ctx->pad_velocity);
	obs_data_set_int(response_data, "pad_index", ctx->pad_index);
	obs_data_set_double(response_data, "kick_onset", (double)ctx->kick_onset);
	obs_data_set_double(response_data, "snare_onset", (double)ctx->snare_onset);
	obs_data_set_double(response_data, "hat_onset", (double)ctx->hat_onset);
	obs_data_set_double(response_data, "beat_1_4", (double)ctx->beat_1_4);
	obs_data_set_double(response_data, "beat_1_8", (double)ctx->beat_1_8);
	obs_data_set_double(response_data, "beat_1_16", (double)ctx->beat_1_16);

	/* Shader compile error log + total count for UI badge */
	obs_data_set_int(response_data, "shader_error_count",
	                 ctx->shader_error_count);
	obs_data_array_t *err_arr = obs_data_array_create();
	for (int i = 0; i < 8; i++) {
		if (ctx->shader_errors[i][0] == '\0') continue;
		obs_data_t *e = obs_data_create();
		obs_data_set_string(e, "msg", ctx->shader_errors[i]);
		obs_data_array_push_back(err_arr, e);
		obs_data_release(e);
	}
	obs_data_set_array(response_data, "shader_errors", err_arr);
	obs_data_array_release(err_arr);

	/* Pending-effect state for UI quantize indicator */
	obs_data_set_bool(response_data, "effect_pending",
	                  (bool)ctx->effect_pending);
	obs_data_set_int(response_data, "effect_quantize",
	                 ctx->pending_effect_quantize);

	obs_data_set_int(response_data, "quality", ctx->gpu_quality);

	/* Diagnostics + toggle state for the Web UI */
	obs_data_set_double(response_data, "render_fps", (double)ctx->render_fps);
	obs_data_set_double(response_data, "audio_hop_hz", (double)ctx->audio_hop_hz);
	obs_data_set_bool(response_data, "transparent_bg", ctx->state_transparent_bg);
	obs_data_set_bool(response_data, "debug_overlay", ctx->state_debug_overlay);
	{
		/* Real FFT spectrum: 64 bins as 2-digit hex (0..255) */
		static const char hex[] = "0123456789abcdef";
		char spec[VJLINK_SPECTRUM_BINS * 2 + 1];
		for (int i = 0; i < VJLINK_SPECTRUM_BINS; i++) {
			float v = ctx->spectrum[i];
			int b = (int)(v * 255.0f + 0.5f);
			if (b < 0) b = 0;
			if (b > 255) b = 255;
			spec[i * 2] = hex[b >> 4];
			spec[i * 2 + 1] = hex[b & 15];
		}
		spec[VJLINK_SPECTRUM_BINS * 2] = '\0';
		obs_data_set_string(response_data, "spectrum", spec);
		/* Spectrum bin b covers FFT bins 512^(b/64)..512^((b+1)/64):
		 * Hz = spectrum_bin_hz * 512^(b/64) */
		obs_data_set_double(response_data, "spectrum_bin_hz",
		                    (double)ctx->audio_sample_rate / VJLINK_FFT_SIZE);
	}
	set_band_edges_fields(response_data, ctx);
	{
		bool osc_on = false;
		char osc_host[64];
		int osc_port = 0, osc_rate = 0;
		vjlink_osc_get_config(&osc_on, osc_host, sizeof(osc_host),
		                      &osc_port, &osc_rate);
		obs_data_set_bool(response_data, "osc_enabled", osc_on);
		obs_data_set_string(response_data, "osc_host", osc_host);
		obs_data_set_int(response_data, "osc_port", osc_port);
		obs_data_set_int(response_data, "osc_rate", osc_rate);
	}

	/* LFO values */
	obs_data_t *lfo_data = obs_data_create();
	for (int i = 0; i < VJLINK_NUM_LFOS; i++) {
		char key[16];
		snprintf(key, sizeof(key), "lfo_%d", i);
		obs_data_set_double(lfo_data, key,
		                    (double)ctx->lfo_values[i]);
	}
	obs_data_set_obj(response_data, "lfos", lfo_data);
	obs_data_release(lfo_data);

	/* Band effect activation values */
	if (ctx->active_band_fx) {
		obs_data_t *band_fx_data = obs_data_create();
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			char key[32];
			snprintf(key, sizeof(key), "band_%d_activation", i);
			obs_data_set_double(band_fx_data, key,
			     (double)ctx->active_band_fx->slots[i].current_activation);
			snprintf(key, sizeof(key), "band_%d_effect", i);
			obs_data_set_string(band_fx_data, key,
			     ctx->active_band_fx->slots[i].effect_id);
			snprintf(key, sizeof(key), "band_%d_target", i);
			obs_data_set_double(band_fx_data, key,
			     (double)ctx->active_band_fx->slots[i].target_activation);
		}
		set_band_fx_control_fields(band_fx_data, ctx);
		obs_data_set_obj(response_data, "band_effects", band_fx_data);
		obs_data_release(band_fx_data);
	}
}

static void set_state_failure(obs_data_t *response_data, const char *error)
{
	obs_data_set_bool(response_data, "success", false);
	obs_data_set_string(response_data, "error", error ? error : "State request failed");
}

static void copy_cjson_object_to_obs_data(obs_data_t *data, cJSON *object);

static void set_cjson_value(obs_data_t *data, const char *key, cJSON *value)
{
	if (!key || !value)
		return;

	if (cJSON_IsString(value)) {
		obs_data_set_string(data, key, value->valuestring);
	} else if (cJSON_IsBool(value)) {
		obs_data_set_bool(data, key, cJSON_IsTrue(value));
	} else if (cJSON_IsNumber(value)) {
		obs_data_set_double(data, key, value->valuedouble);
	} else if (cJSON_IsObject(value)) {
		obs_data_t *child = obs_data_create();
		copy_cjson_object_to_obs_data(child, value);
		obs_data_set_obj(data, key, child);
		obs_data_release(child);
	} else if (cJSON_IsArray(value)) {
		obs_data_array_t *arr = obs_data_array_create();
		cJSON *item;
		cJSON_ArrayForEach(item, value) {
			obs_data_t *child = obs_data_create();
			if (cJSON_IsObject(item)) {
				copy_cjson_object_to_obs_data(child, item);
			} else {
				set_cjson_value(child, "value", item);
			}
			obs_data_array_push_back(arr, child);
			obs_data_release(child);
		}
		obs_data_set_array(data, key, arr);
		obs_data_array_release(arr);
	}
}

static void copy_cjson_object_to_obs_data(obs_data_t *data, cJSON *object)
{
	cJSON *item;
	if (!data || !cJSON_IsObject(object))
		return;

	for (item = object->child; item; item = item->next)
		set_cjson_value(data, item->string, item);
}

static bool set_state_json_response(obs_data_t *response_data)
{
	char *json = NULL;
	cJSON *root;

	if (!vjlink_state_export_json(&json) || !json)
		return false;

	root = cJSON_Parse(json);
	if (!root) {
		bfree(json);
		return false;
	}

	copy_cjson_object_to_obs_data(response_data, root);
	obs_data_set_string(response_data, "state_json", json);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	cJSON_Delete(root);
	bfree(json);
	return true;
}

static char *extract_state_json_from_request(obs_data_t *request_data)
{
	const char *state_json = obs_data_get_string(request_data, "state_json");
	obs_data_t *state_obj = NULL;
	const char *json = NULL;
	char *copy = NULL;

	if (state_json && *state_json)
		return bstrdup(state_json);

	state_obj = obs_data_get_obj(request_data, "state");
	if (!state_obj)
		state_obj = obs_data_get_obj(request_data, "settings");
	if (state_obj) {
		json = obs_data_get_json(state_obj);
		if (json && *json)
			copy = bstrdup(json);
		obs_data_release(state_obj);
		return copy;
	}

	json = obs_data_get_json(request_data);
	return (json && *json) ? bstrdup(json) : NULL;
}

static void handle_get_full_state(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	if (!set_state_json_response(response_data))
		set_state_failure(response_data, "Could not export state");
}

static void handle_set_full_state(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	char *json = extract_state_json_from_request(request_data);
	if (!json) {
		set_state_failure(response_data, "Missing state payload");
		return;
	}

	if (!vjlink_state_apply_json(json)) {
		bfree(json);
		set_state_failure(response_data, "Invalid state payload");
		return;
	}
	bfree(json);

	if (!vjlink_state_save_default()) {
		set_state_failure(response_data, "State applied but could not be saved");
		return;
	}

	if (!set_state_json_response(response_data))
		set_state_failure(response_data, "State applied but could not be exported");
}

static void handle_save_state(obs_data_t *request_data,
                               obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	if (!vjlink_state_save_default()) {
		set_state_failure(response_data, "Could not save state");
		return;
	}

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	obs_data_set_string(response_data, "state_path",
	                    vjlink_state_get_path());
}

static void handle_load_state(obs_data_t *request_data,
                               obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	if (!vjlink_state_load_default()) {
		set_state_failure(response_data, "Could not load state");
		return;
	}

	if (!set_state_json_response(response_data))
		set_state_failure(response_data, "Could not export loaded state");
}

static void handle_list_profiles(obs_data_t *request_data,
                                  obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);
	char **names = NULL;
	uint32_t count = 0;
	obs_data_array_t *arr = obs_data_array_create();

	if (!vjlink_state_list_profiles(&names, &count)) {
		obs_data_array_release(arr);
		set_state_failure(response_data, "Could not list profiles");
		return;
	}

	for (uint32_t i = 0; i < count; i++) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", names[i] ? names[i] : "");
		obs_data_array_push_back(arr, item);
		obs_data_release(item);
	}

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	obs_data_set_array(response_data, "profiles", arr);
	obs_data_array_release(arr);
	vjlink_state_free_profile_list(names, count);
}

static void handle_save_profile_v2(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *name = obs_data_get_string(request_data, "name");
	char *json = extract_state_json_from_request(request_data);

	if (!name || !*name)
		name = obs_data_get_string(request_data, "profile_name");
	if (!name || !*name) {
		bfree(json);
		set_state_failure(response_data, "Missing profile name");
		return;
	}
	if (!json) {
		set_state_failure(response_data, "Missing profile state");
		return;
	}
	if (!vjlink_state_save_profile(name, json)) {
		bfree(json);
		set_state_failure(response_data, "Could not save profile");
		return;
	}

	bfree(json);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	obs_data_set_string(response_data, "name", name);
}

static void handle_load_profile_v2(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *name = obs_data_get_string(request_data, "name");
	char *json = NULL;
	cJSON *root;

	if (!name || !*name)
		name = obs_data_get_string(request_data, "profile_name");
	if (!name || !*name) {
		set_state_failure(response_data, "Missing profile name");
		return;
	}
	if (!vjlink_state_load_profile(name, &json) || !json) {
		set_state_failure(response_data, "Could not load profile");
		return;
	}

	root = cJSON_Parse(json);
	if (!root) {
		bfree(json);
		set_state_failure(response_data, "Profile JSON is invalid");
		return;
	}

	copy_cjson_object_to_obs_data(response_data, root);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	obs_data_set_string(response_data, "name", name);
	obs_data_set_string(response_data, "state_json", json);
	obs_data_set_bool(response_data, "applied", false);
	cJSON_Delete(root);
	bfree(json);
}

static void handle_delete_profile_v2(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *name = obs_data_get_string(request_data, "name");

	if (!name || !*name)
		name = obs_data_get_string(request_data, "profile_name");
	if (!name || !*name) {
		set_state_failure(response_data, "Missing profile name");
		return;
	}

	if (!vjlink_state_delete_profile(name)) {
		set_state_failure(response_data, "Could not delete profile");
		return;
	}

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "schema_version",
	                 VJLINK_STATE_SCHEMA_VERSION);
	obs_data_set_string(response_data, "name", name);
}

/* --- Band Effect Handlers --- */

static void handle_set_band_effect(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx->active_band_fx) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "No active compositor");
		return;
	}

	int band = (int)obs_data_get_int(request_data, "band");
	const char *effect_id = obs_data_get_string(request_data, "effect_id");
	float threshold = (float)obs_data_get_double(request_data, "threshold");
	float intensity = (float)obs_data_get_double(request_data, "intensity");
	float attack = obs_data_has_user_value(request_data, "attack")
		? (float)obs_data_get_double(request_data, "attack") : 0.65f;
	float release = obs_data_has_user_value(request_data, "release")
		? (float)obs_data_get_double(request_data, "release") : 0.18f;
	float hold = obs_data_has_user_value(request_data, "hold")
		? (float)obs_data_get_double(request_data, "hold") : 6.0f;
	int blend_mode = obs_data_has_user_value(request_data, "blend_mode")
		? (int)obs_data_get_int(request_data, "blend_mode") : VJLINK_BLEND_ADD;
	float blend_alpha = obs_data_has_user_value(request_data, "blend_alpha")
		? (float)obs_data_get_double(request_data, "blend_alpha") : 1.0f;

	vjlink_band_effects_set_slot(ctx->active_band_fx, band,
	                              effect_id, threshold, intensity);
	vjlink_band_effects_set_slot_response(ctx->active_band_fx, band,
	                                       attack, release, hold);
	if (band >= 0 && band < VJLINK_NUM_BANDS) {
		struct vjlink_band_slot *slot = &ctx->active_band_fx->slots[band];
		if (blend_mode < VJLINK_BLEND_NORMAL || blend_mode > VJLINK_BLEND_SCREEN)
			blend_mode = VJLINK_BLEND_ADD;
		if (blend_alpha < 0.0f)
			blend_alpha = 0.0f;
		if (blend_alpha > 1.0f)
			blend_alpha = 1.0f;
		slot->blend_mode = (enum vjlink_blend_mode)blend_mode;
		slot->blend_alpha = blend_alpha;
	}

	obs_data_set_bool(response_data, "success", true);
	blog(LOG_INFO, "[VJLink] WebSocket: band %d effect set to '%s'",
	     band, effect_id);
}

static void handle_get_band_effects(obs_data_t *request_data,
                                     obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	obs_data_set_bool(response_data, "success", true);

	obs_data_array_t *arr = obs_data_array_create();

	if (ctx->active_band_fx) {
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			struct vjlink_band_slot *s = &ctx->active_band_fx->slots[i];
			obs_data_t *band_data = obs_data_create();
			obs_data_set_int(band_data, "band", i);
			obs_data_set_string(band_data, "effect_id", s->effect_id);
			obs_data_set_double(band_data, "threshold", (double)s->threshold);
			obs_data_set_double(band_data, "intensity", (double)s->intensity);
			obs_data_set_double(band_data, "attack", (double)s->attack);
			obs_data_set_double(band_data, "release", (double)s->release);
			obs_data_set_double(band_data, "hold", (double)s->hold_frames);
			obs_data_set_int(band_data, "blend_mode", (int)s->blend_mode);
			obs_data_set_double(band_data, "blend_alpha", (double)s->blend_alpha);
			obs_data_set_bool(band_data, "enabled", s->enabled);
			obs_data_set_double(band_data, "activation",
			                    (double)s->current_activation);
			obs_data_array_push_back(arr, band_data);
			obs_data_release(band_data);
		}
	}

	/* Render order */
	obs_data_array_t *order_arr = obs_data_array_create();
	if (ctx->active_band_fx) {
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			obs_data_t *od = obs_data_create();
			obs_data_set_int(od, "band", ctx->active_band_fx->render_order[i]);
			obs_data_array_push_back(order_arr, od);
			obs_data_release(od);
		}
	}
	obs_data_set_array(response_data, "render_order", order_arr);
	obs_data_array_release(order_arr);

	obs_data_set_array(response_data, "bands", arr);
	obs_data_array_release(arr);
}

static void handle_set_band_order(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx->active_band_fx) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "No active compositor");
		return;
	}

	obs_data_array_t *arr = obs_data_get_array(request_data, "order");
	if (!arr) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'order' array");
		return;
	}

	int order[VJLINK_NUM_BANDS] = {0};
	size_t n = obs_data_array_count(arr);
	if (n != VJLINK_NUM_BANDS) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "order must have 4 entries");
		obs_data_array_release(arr);
		return;
	}
	for (size_t i = 0; i < n; i++) {
		obs_data_t *e = obs_data_array_item(arr, i);
		order[i] = (int)obs_data_get_int(e, "band");
		obs_data_release(e);
	}
	obs_data_array_release(arr);

	vjlink_band_effects_set_order(ctx->active_band_fx, order);
	obs_data_set_bool(response_data, "success", true);
}

static void handle_set_source_trigger(obs_data_t *request_data,
                                       obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx->active_source_triggers) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "No active compositor");
		return;
	}

	int slot = (int)obs_data_get_int(request_data, "slot");
	const char *source = obs_data_get_string(request_data, "source_name");
	int mode = (int)obs_data_get_int(request_data, "trigger_mode");
	int band = (int)obs_data_get_int(request_data, "trigger_band");
	float threshold = (float)obs_data_get_double(request_data, "threshold");
	float intensity = (float)obs_data_get_double(request_data, "intensity");
	const char *effect_id = obs_data_get_string(request_data, "effect_id");

	vjlink_source_trigger_set(ctx->active_source_triggers, slot,
	                           source, (enum vjlink_source_trigger_mode)mode,
	                           band, threshold, intensity);

	/* Set optional per-source effect */
	if (effect_id)
		vjlink_source_trigger_set_effect(ctx->active_source_triggers,
		                                  slot, effect_id);

	obs_data_set_bool(response_data, "success", true);
}

static void handle_get_source_triggers(obs_data_t *request_data,
                                        obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	obs_data_set_bool(response_data, "success", true);

	obs_data_array_t *arr = obs_data_array_create();

	if (ctx->active_source_triggers) {
		for (int i = 0; i < VJLINK_MAX_SOURCE_TRIGGERS; i++) {
			struct vjlink_source_trigger *t =
				&ctx->active_source_triggers->triggers[i];
			if (!t->enabled)
				continue;

			obs_data_t *td = obs_data_create();
			obs_data_set_int(td, "slot", i);
			obs_data_set_string(td, "source_name", t->source_name);
			obs_data_set_string(td, "effect_id", t->effect_id);
			obs_data_set_int(td, "trigger_mode", (int)t->trigger_mode);
			obs_data_set_int(td, "trigger_band", t->trigger_band);
			obs_data_set_double(td, "threshold", (double)t->threshold);
			obs_data_set_double(td, "intensity", (double)t->intensity);
			obs_data_set_bool(td, "currently_visible",
			                  t->currently_visible);
			obs_data_array_push_back(arr, td);
			obs_data_release(td);
		}
	}

	obs_data_set_array(response_data, "triggers", arr);
	obs_data_array_release(arr);
}

static void handle_set_media_layer(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx->active_media_layers) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "No active compositor");
		return;
	}

	int index = (int)obs_data_get_int(request_data, "layer");
	const char *path = obs_data_get_string(request_data, "path");
	int mode = (int)obs_data_get_int(request_data, "trigger_mode");
	int band = (int)obs_data_get_int(request_data, "trigger_band");
	float threshold = (float)obs_data_get_double(request_data, "threshold");
	float intensity = (float)obs_data_get_double(request_data, "intensity");

	vjlink_media_layer_set(ctx->active_media_layers, index, path,
	                        (enum vjlink_media_trigger_mode)mode,
	                        band, threshold, intensity);

	obs_data_set_bool(response_data, "success", true);
}

static void handle_get_media_layers(obs_data_t *request_data,
                                     obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	obs_data_set_bool(response_data, "success", true);

	obs_data_array_t *arr = obs_data_array_create();

	if (ctx->active_media_layers) {
		for (int i = 0; i < VJLINK_MAX_MEDIA_LAYERS; i++) {
			struct vjlink_media_layer *l =
				&ctx->active_media_layers->layers[i];
			if (!l->enabled)
				continue;

			obs_data_t *ld = obs_data_create();
			obs_data_set_int(ld, "layer", i);
			obs_data_set_string(ld, "path", l->path);
			obs_data_set_int(ld, "trigger_mode", (int)l->trigger_mode);
			obs_data_set_int(ld, "trigger_band", l->trigger_band);
			obs_data_set_double(ld, "threshold", (double)l->threshold);
			obs_data_set_double(ld, "intensity", (double)l->intensity);
			obs_data_set_double(ld, "current_opacity",
			                    (double)l->current_opacity);
			obs_data_array_push_back(arr, ld);
			obs_data_release(ld);
		}
	}

	obs_data_set_array(response_data, "layers", arr);
	obs_data_array_release(arr);
}

/* --- Scene/Source Discovery --- */

struct scene_enum_data {
	obs_data_array_t *scenes_arr;
};

static bool enum_scene_items_cb(obs_scene_t *scene, obs_sceneitem_t *item,
                                 void *param)
{
	UNUSED_PARAMETER(scene);
	obs_data_array_t *items_arr = param;

	obs_source_t *src = obs_sceneitem_get_source(item);
	if (!src)
		return true;

	obs_data_t *item_data = obs_data_create();
	obs_data_set_string(item_data, "name", obs_source_get_name(src));
	obs_data_set_string(item_data, "type",
	                    obs_source_get_id(src));
	obs_data_set_bool(item_data, "visible",
	                  obs_sceneitem_visible(item));
	obs_data_array_push_back(items_arr, item_data);
	obs_data_release(item_data);

	return true;
}

/*
 * Use obs_enum_sources to find all sources. This is more reliable than
 * obs_enum_scenes which may not be available in all OBS versions.
 * We iterate all sources, identify scenes, then enumerate their items.
 */
static bool enum_all_sources_cb(void *data, obs_source_t *source)
{
	struct scene_enum_data *sed = data;

	/* Check if this source is a scene */
	obs_scene_t *scene = obs_scene_from_source(source);
	if (!scene)
		return true;

	obs_data_t *scene_data = obs_data_create();
	obs_data_set_string(scene_data, "name",
	                    obs_source_get_name(source));

	/* Enumerate items in this scene */
	obs_data_array_t *items_arr = obs_data_array_create();
	obs_scene_enum_items(scene, enum_scene_items_cb, items_arr);
	obs_data_set_array(scene_data, "sources", items_arr);
	obs_data_array_release(items_arr);

	obs_data_array_push_back(sed->scenes_arr, scene_data);
	obs_data_release(scene_data);

	return true;
}

static void handle_get_scene_sources(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv);

	obs_data_set_bool(response_data, "success", true);

	struct scene_enum_data sed;
	sed.scenes_arr = obs_data_array_create();

	/* Use obs_enum_sources (works in all OBS versions) */
	obs_enum_sources(enum_all_sources_cb, &sed);

	/* Also try obs_enum_scenes as backup if we found nothing */
	size_t scene_count = obs_data_array_count(sed.scenes_arr);
	if (scene_count == 0) {
		obs_enum_scenes(enum_all_sources_cb, &sed);
	}

	blog(LOG_INFO, "[VJLink] GetSceneSources: found %u scenes",
	     (uint32_t)obs_data_array_count(sed.scenes_arr));

	obs_data_set_array(response_data, "scenes", sed.scenes_arr);
	obs_data_array_release(sed.scenes_arr);
}

/* --- Sensitivity --- */

static void handle_set_sensitivity(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	int band = (int)obs_data_get_int(request_data, "band");
	double value = obs_data_get_double(request_data, "value");

	if (band >= 0 && band < 4 && value >= 0.0 && value <= 5.0) {
		ctx->band_sensitivity[band] = (float)value;
		obs_data_set_bool(response_data, "success", true);
	} else if (band == -1) {
		/* Set all bands at once (0 = mute is valid) */
		for (int i = 0; i < 4; i++) {
			char key[16];
			snprintf(key, sizeof(key), "band_%d", i);
			if (!obs_data_has_user_value(request_data, key))
				continue;
			double v = obs_data_get_double(request_data, key);
			if (v >= 0.0 && v <= 5.0)
				ctx->band_sensitivity[i] = (float)v;
		}
		obs_data_set_bool(response_data, "success", true);
	} else {
		obs_data_set_bool(response_data, "success", false);
	}
}

static void handle_set_audio_controls(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();

	if (obs_data_has_user_value(request_data, "master_gain")) {
		double gain = obs_data_get_double(request_data, "master_gain");
		if (gain < 0.01)
			gain = 0.01;
		if (gain > 5.0)
			gain = 5.0;
		ctx->audio_master_gain = (float)gain;
	}

	if (obs_data_has_user_value(request_data, "auto_level"))
		ctx->audio_auto_level = obs_data_get_bool(request_data, "auto_level");

	if (obs_data_has_user_value(request_data, "fall_rate")) {
		double fall = obs_data_get_double(request_data, "fall_rate");
		if (fall < 0.01)
			fall = 0.01;
		if (fall > 0.50)
			fall = 0.50;
		ctx->audio_fall_rate = (float)fall;
		if (!obs_data_get_bool(request_data, "preserve_response"))
			ctx->audio_release_rate = (float)fall;
	}

	vjlink_state_set_audio_response(ctx->audio_response_profile,
	                                (double)ctx->audio_attack_rate,
	                                (double)ctx->audio_release_rate,
	                                (double)ctx->audio_raw_mix,
	                                (double)ctx->kick_onset_threshold,
	                                (double)ctx->snare_onset_threshold,
	                                (double)ctx->hat_onset_threshold,
	                                (double)ctx->onset_boost,
	                                (double)ctx->peak_decay_rate);
	/* Slider drags send many requests: coalesce the file write */
	vjlink_state_request_save();

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_double(response_data, "audio_master_gain",
	                    (double)ctx->audio_master_gain);
	obs_data_set_double(response_data, "audio_fall_rate",
	                    (double)ctx->audio_fall_rate);
	obs_data_set_bool(response_data, "audio_auto_level",
	                  ctx->audio_auto_level);
}

static double clamp_audio_double(double value, double min_value,
                                 double max_value)
{
	if (value < min_value)
		return min_value;
	if (value > max_value)
		return max_value;
	return value;
}

/* SetBandFxControl { master?: bool, mute_band?: 0-3, mute?: bool,
 * solo?: -1..3 }. Performance switches; they are not saved, so a restart
 * always comes back with every band live. */
static void handle_set_band_fx_control(obs_data_t *request_data,
                                       obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();
	if (obs_data_has_user_value(request_data, "master"))
		ctx->band_fx_master_on = obs_data_get_bool(request_data, "master");
	if (obs_data_has_user_value(request_data, "mute_band")) {
		int band = (int)obs_data_get_int(request_data, "mute_band");
		if (band >= 0 && band < VJLINK_NUM_BANDS) {
			uint32_t bit = 1u << band;
			if (obs_data_get_bool(request_data, "mute"))
				ctx->band_fx_mute_mask |= bit;
			else
				ctx->band_fx_mute_mask &= ~bit;
		}
	}
	if (obs_data_has_user_value(request_data, "solo")) {
		int solo = (int)obs_data_get_int(request_data, "solo");
		ctx->band_fx_solo = (solo >= 0 && solo < VJLINK_NUM_BANDS) ? solo : -1;
	}
	obs_data_set_bool(response_data, "success", true);
	set_band_fx_control_fields(response_data, ctx);
}

/* TestBandEffect { band: 0-3, duration_ms?: 50-3000 (default 400) }:
 * fires the band's effect at full intensity, ignoring the threshold and
 * master / mute / solo, so it can be checked without music. */
static void handle_test_band_effect(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();
	int band = (int)obs_data_get_int(request_data, "band");
	if (band < 0 || band >= VJLINK_NUM_BANDS) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "band must be 0-3");
		return;
	}
	long long ms = obs_data_has_user_value(request_data, "duration_ms")
		? obs_data_get_int(request_data, "duration_ms") : 400;
	if (ms < 50) ms = 50;
	if (ms > 3000) ms = 3000;
	ctx->band_fx_test_until_ns[band] = os_gettime_ns() + (uint64_t)ms * 1000000ULL;
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "band", band);
	obs_data_set_int(response_data, "duration_ms", ms);
}

/* SetBandEdges { edge0..edge4 } or { reset: true }. Missing edges keep
 * their current value; the plugin sanitizes order and spacing and answers
 * with the edges it really uses. */
static void handle_set_band_edges(obs_data_t *request_data,
                                  obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();
	if (obs_data_get_bool(request_data, "reset")) {
		vjlink_state_set_band_edges(NULL);
	} else {
		double edges[VJLINK_BAND_EDGE_COUNT];
		char key[16];
		for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++) {
			snprintf(key, sizeof(key), "edge%d", i);
			edges[i] = obs_data_has_user_value(request_data, key)
				? obs_data_get_double(request_data, key)
				: (double)ctx->band_edges_hz[i];
		}
		vjlink_state_set_band_edges(edges);
	}
	vjlink_state_request_save();
	obs_data_set_bool(response_data, "success", true);
	set_band_edges_fields(response_data, ctx);
}

static void handle_set_audio_response(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);

	struct vjlink_context *ctx = vjlink_get_context();
	const char *profile = obs_data_get_string(request_data, "profile");
	double attack = obs_data_has_user_value(request_data, "attack")
		? obs_data_get_double(request_data, "attack")
		: (double)ctx->audio_attack_rate;
	double release = obs_data_has_user_value(request_data, "release")
		? obs_data_get_double(request_data, "release")
		: (double)ctx->audio_release_rate;
	double raw_mix = obs_data_has_user_value(request_data, "raw_mix")
		? obs_data_get_double(request_data, "raw_mix")
		: (double)ctx->audio_raw_mix;
	double kick_threshold = obs_data_has_user_value(request_data, "kick_threshold")
		? obs_data_get_double(request_data, "kick_threshold")
		: (double)ctx->kick_onset_threshold;
	double snare_threshold = obs_data_has_user_value(request_data, "snare_threshold")
		? obs_data_get_double(request_data, "snare_threshold")
		: (double)ctx->snare_onset_threshold;
	double hat_threshold = obs_data_has_user_value(request_data, "hat_threshold")
		? obs_data_get_double(request_data, "hat_threshold")
		: (double)ctx->hat_onset_threshold;
	double onset_boost = obs_data_has_user_value(request_data, "onset_boost")
		? obs_data_get_double(request_data, "onset_boost")
		: (double)ctx->onset_boost;
	double peak_decay = obs_data_has_user_value(request_data, "peak_decay")
		? obs_data_get_double(request_data, "peak_decay")
		: (double)ctx->peak_decay_rate;

	attack = clamp_audio_double(attack, 0.01, 1.0);
	release = clamp_audio_double(release, 0.01, 0.80);
	raw_mix = clamp_audio_double(raw_mix, 0.0, 1.0);
	kick_threshold = clamp_audio_double(kick_threshold, 0.0, 1.0);
	snare_threshold = clamp_audio_double(snare_threshold, 0.0, 1.0);
	hat_threshold = clamp_audio_double(hat_threshold, 0.0, 1.0);
	onset_boost = clamp_audio_double(onset_boost, 0.1, 4.0);
	peak_decay = clamp_audio_double(peak_decay, 0.80, 0.9999);

	strncpy(ctx->audio_response_profile,
	        (profile && *profile) ? profile : "manual",
	        sizeof(ctx->audio_response_profile) - 1);
	ctx->audio_response_profile[sizeof(ctx->audio_response_profile) - 1] = '\0';
	ctx->audio_attack_rate = (float)attack;
	ctx->audio_release_rate = (float)release;
	ctx->audio_fall_rate = (float)release;
	ctx->audio_raw_mix = (float)raw_mix;
	ctx->kick_onset_threshold = (float)kick_threshold;
	ctx->snare_onset_threshold = (float)snare_threshold;
	ctx->hat_onset_threshold = (float)hat_threshold;
	ctx->onset_boost = (float)onset_boost;
	ctx->peak_decay_rate = (float)peak_decay;

	vjlink_state_set_audio_response(ctx->audio_response_profile,
	                                attack, release, raw_mix,
	                                kick_threshold, snare_threshold,
	                                hat_threshold, onset_boost,
	                                peak_decay);
	if (obs_data_has_user_value(request_data, "beat_gate_beats"))
		vjlink_state_set_beat_gate(
			obs_data_get_double(request_data, "beat_gate_beats"));
	/* Slider drags send many requests: coalesce the file write */
	vjlink_state_request_save();

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_string(response_data, "profile",
	                    ctx->audio_response_profile);
	obs_data_set_double(response_data, "attack", attack);
	obs_data_set_double(response_data, "release", release);
	obs_data_set_double(response_data, "raw_mix", raw_mix);
	obs_data_set_double(response_data, "kick_threshold", kick_threshold);
	obs_data_set_double(response_data, "snare_threshold", snare_threshold);
	obs_data_set_double(response_data, "hat_threshold", hat_threshold);
	obs_data_set_double(response_data, "onset_boost", onset_boost);
	obs_data_set_double(response_data, "peak_decay", peak_decay);
	obs_data_set_double(response_data, "beat_gate_beats",
	                    (double)ctx->beat_gate_beats);
}

/* Pending chain replacement, applied on render thread */
struct vjlink_pending_chain_slot {
	char effect_id[64];
	int  blend_mode; /* enum vjlink_blend_mode */
	float blend_alpha;
};

static void handle_set_chain(obs_data_t *request_data,
                              obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();

	obs_data_array_t *arr = obs_data_get_array(request_data, "effects");
	if (!arr) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'effects' array");
		return;
	}

	size_t n = obs_data_array_count(arr);
	if (n > VJLINK_MAX_CHAIN) n = VJLINK_MAX_CHAIN;

	/* Stash the new chain in the context — it will be applied on
	 * the render thread (we can't touch the compositor here). */
	pthread_mutex_lock(&ctx->mutex);
	ctx->pending_chain_count = (int)n;
	for (size_t i = 0; i < n; i++) {
		obs_data_t *e = obs_data_array_item(arr, i);
		const char *id = obs_data_get_string(e, "effect_id");
		strncpy(ctx->pending_chain[i].effect_id, id ? id : "",
		        sizeof(ctx->pending_chain[i].effect_id) - 1);
		ctx->pending_chain[i].effect_id[63] = '\0';
		int mode = (int)obs_data_get_int(e, "blend_mode");
		if (mode < VJLINK_BLEND_NORMAL || mode > VJLINK_BLEND_SCREEN)
			mode = VJLINK_BLEND_NORMAL;
		ctx->pending_chain[i].blend_mode = mode;
		/* Missing alpha = fully opaque; an explicit 0 is a valid
		 * (muted) layer opacity and must not snap back to 1. */
		double alpha = obs_data_has_user_value(e, "blend_alpha")
			? obs_data_get_double(e, "blend_alpha") : 1.0;
		if (alpha < 0.0) alpha = 0.0;
		if (alpha > 1.0) alpha = 1.0;
		ctx->pending_chain[i].blend_alpha = (float)alpha;
		obs_data_release(e);
	}
	ctx->pending_chain_replace = true;
	/* Queued params targeted the old chain layout */
	ctx->pending_param_count = 0;
	ctx->effect_pending = false;
	pthread_mutex_unlock(&ctx->mutex);
	ctx->active_preset_index = -1;
	vjlink_preset_set_index(-1);
	vjlink_animator_clear();
	obs_data_array_release(arr);

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "chain_length", (int)n);
}

static void handle_set_quality(obs_data_t *request_data,
                                obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();
	int q = (int)obs_data_get_int(request_data, "quality");
	if (q < 0) q = 0;
	if (q > 2) q = 2;
	ctx->gpu_quality = q;
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "quality", q);
}

static void handle_set_osc_config(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	bool enabled = obs_data_get_bool(request_data, "enabled");
	const char *host = obs_data_get_string(request_data, "host");
	int port = (int)obs_data_get_int(request_data, "port");
	int rate = (int)obs_data_get_int(request_data, "rate_hz");
	if (port <= 0) port = 7000;
	if (rate <= 0) rate = 30;
	vjlink_osc_configure(enabled, (host && host[0]) ? host : "127.0.0.1",
	                     port, rate);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_bool(response_data, "enabled", enabled);
	obs_data_set_string(response_data, "host", host && host[0] ? host : "127.0.0.1");
	obs_data_set_int(response_data, "port", port);
	obs_data_set_int(response_data, "rate_hz", rate);
}

static void handle_set_palette(obs_data_t *request_data,
                                obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();
	int pid = (int)obs_data_get_int(request_data, "palette_id");
	if (pid < 0) pid = 0;
	if (pid > 5) pid = 5;
	ctx->palette_id = pid;
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "palette_id", pid);
}

static void handle_set_macros(obs_data_t *request_data,
                               obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();

	if (obs_data_has_user_value(request_data, "energy")) {
		double v = obs_data_get_double(request_data, "energy");
		ctx->macro_energy = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "chaos")) {
		double v = obs_data_get_double(request_data, "chaos");
		ctx->macro_chaos = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "speed")) {
		double v = obs_data_get_double(request_data, "speed");
		ctx->macro_speed = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "color")) {
		double v = obs_data_get_double(request_data, "color");
		ctx->macro_color = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "react")) {
		double v = obs_data_get_double(request_data, "react");
		ctx->macro_react = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "strobe_safety")) {
		double v = obs_data_get_double(request_data, "strobe_safety");
		ctx->strobe_safety_max = (float)(v < 0 ? 0 : (v > 1 ? 1 : v));
	}
	if (obs_data_has_user_value(request_data, "strobe_rate_limit")) {
		/* Hz cap for flash_rate/strobe_rate params. 0 = limiter OFF */
		double v = obs_data_get_double(request_data, "strobe_rate_limit");
		ctx->strobe_rate_limit_hz = (float)(v < 0 ? 0 : (v > 40 ? 40 : v));
		ctx->strobe_rate_limit_pending = true;
	}
	/* Keep the safety settings in the persisted backend state; they
	 * were reset to defaults on every OBS restart before. */
	vjlink_state_set_strobe((double)ctx->strobe_safety_max,
	                        (double)ctx->strobe_rate_limit_hz);
	vjlink_state_request_save();

	obs_data_set_bool(response_data, "success", true);
}

static void handle_set_pad_state(obs_data_t *request_data,
                                  obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	struct vjlink_context *ctx = vjlink_get_context();

	int index = (int)obs_data_get_int(request_data, "index");
	bool down = obs_data_has_user_value(request_data, "down")
		? obs_data_get_bool(request_data, "down") : true;
	double velocity = obs_data_has_user_value(request_data, "velocity")
		? obs_data_get_double(request_data, "velocity") : 1.0;

	if (index < 0)
		index = 0;
	if (index > 127)
		index = 127;
	if (velocity < 0.0)
		velocity = 0.0;
	if (velocity > 1.0)
		velocity = 1.0;

	ctx->pad_index = down ? index : -1;
	ctx->pad_trigger = down ? 1.0f : 0.0f;
	ctx->pad_velocity = down ? (float)velocity : 0.0f;

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "pad_index", ctx->pad_index);
	obs_data_set_double(response_data, "pad_trigger", (double)ctx->pad_trigger);
	obs_data_set_double(response_data, "pad_velocity", (double)ctx->pad_velocity);
}

/* --- Band Effect Params --- */

static void handle_set_band_param(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	int band = (int)obs_data_get_int(request_data, "band");
	const char *param = obs_data_get_string(request_data, "param");
	double value = obs_data_get_double(request_data, "value");

	struct vjlink_context *ctx = vjlink_get_context();
	struct vjlink_band_effects *bfx = ctx->active_band_fx;

	if (!bfx || band < 0 || band >= VJLINK_NUM_BANDS || !param || !*param) {
		obs_data_set_bool(response_data, "success", false);
		return;
	}

	struct vjlink_band_slot *slot = &bfx->slots[band];
	if (!slot->entry) {
		obs_data_set_bool(response_data, "success", false);
		return;
	}

	for (uint32_t i = 0; i < slot->entry->param_count; i++) {
		if (strcmp(slot->entry->params[i].name, param) == 0) {
			slot->requested_param_values[i][0] = (float)value;
			slot->param_values[i][0] =
				vjlink_strobe_limit_rate(param, (float)value);
			obs_data_set_bool(response_data, "success", true);
			blog(LOG_DEBUG, "[VJLink] SetBandParam band=%d '%s'=%.3f OK",
			     band, param, value);
			return;
		}
	}

	blog(LOG_DEBUG, "[VJLink] SetBandParam band=%d '%s' NO MATCH in '%s'",
	     band, param, slot->entry->id);
	obs_data_set_bool(response_data, "success", false);
}

/* Batch version of SetBandParam: { "band", "params": [ { "param",
 * "value" }, ... ] } */
static void handle_set_band_params(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	int band = (int)obs_data_get_int(request_data, "band");
	struct vjlink_context *ctx = vjlink_get_context();
	struct vjlink_band_effects *bfx = ctx->active_band_fx;
	obs_data_array_t *arr = obs_data_get_array(request_data, "params");

	if (!bfx || band < 0 || band >= VJLINK_NUM_BANDS || !arr ||
	    !bfx->slots[band].entry) {
		obs_data_array_release(arr);
		obs_data_set_bool(response_data, "success", false);
		return;
	}

	struct vjlink_band_slot *slot = &bfx->slots[band];
	size_t n = obs_data_array_count(arr);
	int matched = 0;
	for (size_t i = 0; i < n; i++) {
		obs_data_t *e = obs_data_array_item(arr, i);
		const char *param = obs_data_get_string(e, "param");
		for (uint32_t k = 0; param && k < slot->entry->param_count; k++) {
			if (strcmp(slot->entry->params[k].name, param) == 0) {
				float v = (float)obs_data_get_double(e, "value");
				slot->requested_param_values[k][0] = v;
				slot->param_values[k][0] =
					vjlink_strobe_limit_rate(param, v);
				matched++;
				break;
			}
		}
		obs_data_release(e);
	}
	obs_data_array_release(arr);

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "matched", matched);
}

/* Compile effects ahead of use: { "effects": [ "id", ... ] } or
 * [ { "effect_id": "id" }, ... ]. One per rendered frame. */
/* Live audio mappings, evaluated in the plugin every frame:
 * { "chain_index": 0, "effect_id": "plasma_classic", "mappings": [
 *   { "param", "source", "band", "amount", "min", "max", "base",
 *     "threshold", "smoothing", "curve" }, ... ] }
 * source: band | band_norm | kick | snare | hat | beat | energy |
 *         brightness | drop | rms. Replaces the slot's previous set. */
static void handle_set_param_mappings(obs_data_t *request_data,
                                      obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	int chain_index = (int)obs_data_get_int(request_data, "chain_index");
	const char *effect_id = obs_data_get_string(request_data, "effect_id");
	if (chain_index < 0 || chain_index >= VJLINK_MAX_CHAIN) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "chain_index out of range");
		return;
	}
	struct vjlink_effect_entry *entry =
		(effect_id && *effect_id) ? vjlink_effect_system_find(effect_id) : NULL;

	struct vjlink_anim_binding list[VJLINK_MAX_ACTIVE_ANIMS];
	int n = 0;
	obs_data_array_t *arr = obs_data_get_array(request_data, "mappings");
	size_t count = arr ? obs_data_array_count(arr) : 0;
	for (size_t i = 0; entry && i < count && n < VJLINK_MAX_ACTIVE_ANIMS; i++) {
		obs_data_t *m = obs_data_array_item(arr, i);
		const char *param = obs_data_get_string(m, "param");
		const char *source = obs_data_get_string(m, "source");
		int index = -1;
		for (uint32_t k = 0; param && k < entry->param_count; k++) {
			if (strcmp(entry->params[k].name, param) == 0) {
				index = (int)k;
				break;
			}
		}
		if (index >= 0) {
			struct vjlink_anim_binding *b = &list[n++];
			memset(b, 0, sizeof(*b));
			strncpy(b->param_name, param, sizeof(b->param_name) - 1);
			/* "band" = the main band values (auto-levelled by
			 * default), "beat" = beat_pulse */
			const char *src = (!source || !*source || !strcmp(source, "band"))
				? "audio_band"
				: !strcmp(source, "beat") ? "beat_pulse" : source;
			strncpy(b->source_type, src, sizeof(b->source_type) - 1);
			b->param_index = index;
			b->band_index = (int)obs_data_get_int(m, "band");
			b->lfo_index = -1;
			b->has_range = true;
			b->range_min = (float)obs_data_get_double(m, "min");
			b->range_max = (float)obs_data_get_double(m, "max");
			if (!(b->range_max > b->range_min)) {
				b->range_min = entry->params[index].min_val;
				b->range_max = entry->params[index].max_val;
			}
			b->base = obs_data_has_user_value(m, "base")
				? (float)obs_data_get_double(m, "base")
				: entry->params[index].default_val[0];
			b->amount = obs_data_has_user_value(m, "amount")
				? (float)obs_data_get_double(m, "amount") : 0.5f;
			b->threshold = (float)obs_data_get_double(m, "threshold");
			b->smoothing = obs_data_has_user_value(m, "smoothing")
				? (float)obs_data_get_double(m, "smoothing") : 0.35f;
			b->curve = (int)obs_data_get_int(m, "curve");
		}
		obs_data_release(m);
	}
	obs_data_array_release(arr);

	int set = vjlink_animator_set_ui_mappings(chain_index,
		effect_id ? effect_id : "", list, n);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "count", set);
}

static void handle_prewarm_effects(obs_data_t *request_data,
                                   obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	obs_data_array_t *arr = obs_data_get_array(request_data, "effects");
	size_t n = arr ? obs_data_array_count(arr) : 0;
	for (size_t i = 0; i < n; i++) {
		obs_data_t *e = obs_data_array_item(arr, i);
		const char *id = obs_data_get_string(e, "effect_id");
		if (!id || !*id)
			id = obs_data_get_string(e, "value");
		if (id && *id && vjlink_effect_system_find(id))
			vjlink_queue_prewarm(id);
		obs_data_release(e);
	}
	obs_data_array_release(arr);
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_int(response_data, "queued", (long long)n);
}

/* --- Logo + Transparent BG --- */

static void handle_set_logo(obs_data_t *request_data,
                             obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *path = obs_data_get_string(request_data, "path");
	int slot = (int)obs_data_get_int(request_data, "slot"); /* 0,1,2 */
	if (slot < 0 || slot > 2) slot = 0;
	struct vjlink_context *ctx = vjlink_get_context();

	if (path) {
		/* Strip surrounding quotes */
		size_t len = strlen(path);
		const char *start = path;
		if (len >= 2 && (path[0] == '"' || path[0] == '\'') &&
		    (path[len-1] == '"' || path[len-1] == '\'')) {
			start = path + 1;
			len -= 2;
		}
		char *target_path = (slot == 0) ? ctx->pending_logo_path :
		                    (slot == 1) ? ctx->pending_logo_path2 :
		                                  ctx->pending_logo_path3;
		volatile bool *target_flag = (slot == 0) ? &ctx->logo_pending :
		                             (slot == 1) ? &ctx->logo_pending2 :
		                                           &ctx->logo_pending3;
		size_t buf_size = sizeof(ctx->pending_logo_path);
		if (len >= buf_size) len = buf_size - 1;
		memcpy(target_path, start, len);
		target_path[len] = '\0';
		*target_flag = true;
		obs_data_set_bool(response_data, "success", true);
	} else {
		obs_data_set_bool(response_data, "success", false);
	}
}

static void handle_set_debug_overlay(obs_data_t *request_data,
                                     obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	/* Applied on the render thread like SetTransparentBg; works for any
	 * compositor source name (the UI used to guess the name). */
	struct vjlink_context *ctx = vjlink_get_context();
	ctx->pending_debug_overlay = obs_data_get_bool(request_data, "enabled");
	ctx->debug_overlay_pending = true;
	obs_data_set_bool(response_data, "success", true);
}

static void handle_set_logo_mesh(obs_data_t *request_data,
                                 obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *path = obs_data_get_string(request_data, "path");
	if (!path || strlen(path) >= 512) {
		obs_data_set_bool(response_data, "success", false);
		return;
	}
	/* Accept only the workshop's bounded binary format. The full mesh is
	 * validated before replacing the graphics resource on the render thread. */
	if (path[0]) {
		FILE *file = os_fopen(path, "rb");
		char magic[8] = {0};
		bool valid = file && fread(magic, 1, 8, file) == 8 &&
		             memcmp(magic, "VJMESH1\0", 8) == 0;
		if (file) fclose(file);
		if (!valid) {
			obs_data_set_bool(response_data, "success", false);
			return;
		}
	}
	struct vjlink_context *ctx = vjlink_get_context();
	memcpy(ctx->pending_logo_mesh_path, path, strlen(path) + 1);
	ctx->logo_mesh_pending = true;
	obs_data_set_bool(response_data, "success", true);
}

static void handle_set_transparent_bg(obs_data_t *request_data,
                                       obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	bool enabled = obs_data_get_bool(request_data, "enabled");

	/* Set flag in context — compositor picks it up on next render */
	struct vjlink_context *ctx = vjlink_get_context();
	ctx->pending_transparent_bg = enabled;
	ctx->transparent_bg_pending = true;
	obs_data_set_bool(response_data, "success", true);
}

/* --- Per-effect music routing (inputs + reactions) --- */

/* True when the shader declares `uniform <type> name` */
static bool shader_has_uniform(const char *src, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = strstr(src, name); p; p = strstr(p + 1, name)) {
		bool left = p == src ||
			!(isalnum((unsigned char)p[-1]) || p[-1] == '_');
		bool right = !(isalnum((unsigned char)p[n]) || p[n] == '_');
		if (!left || !right)
			continue;
		const char *line = p;
		while (line > src && line[-1] != '\n')
			line--;
		const char *u = strstr(line, "uniform");
		if (u && u < p)
			return true;
	}
	return false;
}

/* Which music inputs this effect's shader really reads. A comma list:
 * obs_data arrays only hold objects, an array of strings arrives empty. */
static void add_used(char *list, size_t size, const char *name)
{
	size_t len = strlen(list);
	snprintf(list + len, size - len, "%s%s", len ? "," : "", name);
}

static void add_inputs_used(cJSON *root,
                            const struct vjlink_effect_entry *entry)
{
	char used[128] = "";
	char *src = entry->effect_path[0]
		? os_quick_read_utf8_file(entry->effect_path) : NULL;
	if (!src) {
		cJSON_AddStringToObject(root, "inputs_used", used);
		return;
	}
	static const char *const band_names[] = {
		"bands", "bands_raw", "audio_bands_norm", NULL};
	static const char *const beat_names[] = {
		"beat_phase", "beat_1_4", "beat_1_8", "beat_1_16",
		"audio_beat_pulse", NULL};
	bool bands = false, beat = false;
	for (int i = 0; band_names[i]; i++)
		bands = bands || shader_has_uniform(src, band_names[i]);
	for (int i = 0; beat_names[i]; i++)
		beat = beat || shader_has_uniform(src, beat_names[i]);

	if (bands) {
		add_used(used, sizeof(used), "bass");
		add_used(used, sizeof(used), "lowmid");
		add_used(used, sizeof(used), "highmid");
		add_used(used, sizeof(used), "treble");
	}
	if (shader_has_uniform(src, "kick_onset"))
		add_used(used, sizeof(used), "kick");
	if (shader_has_uniform(src, "snare_onset"))
		add_used(used, sizeof(used), "snare");
	if (shader_has_uniform(src, "hat_onset"))
		add_used(used, sizeof(used), "hat");
	if (shader_has_uniform(src, "onset_strength"))
		add_used(used, sizeof(used), "onset");
	if (beat)
		add_used(used, sizeof(used), "beat");
	if (shader_has_uniform(src, "rms"))
		add_used(used, sizeof(used), "level");
	cJSON_AddStringToObject(root, "inputs_used", used);
	cJSON_AddBoolToObject(root, "reads_spectrum",
		shader_has_uniform(src, "audio_tex"));
	bfree(src);
}

static void add_reaction_list(cJSON *root, const char *key,
                              const struct vjlink_effect_entry *entry,
                              const struct vjlink_reaction *list,
                              uint32_t count)
{
	cJSON *arr = cJSON_AddArrayToObject(root, key);
	for (uint32_t i = 0; arr && i < count; i++) {
		const struct vjlink_reaction *r = &list[i];
		if (r->param_index < 0 || (uint32_t)r->param_index >= entry->param_count)
			continue;
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "param",
		                        entry->params[r->param_index].name);
		cJSON_AddStringToObject(node, "on",
		                        vjlink_react_source_name(r->source));
		cJSON_AddNumberToObject(node, "amount", r->amount);
		cJSON_AddStringToObject(node, "curve",
		                        vjlink_react_curve_name(r->curve));
		cJSON_AddNumberToObject(node, "smoothing", r->smoothing);
		cJSON_AddItemToArray(arr, node);
	}
}

static void effect_audio_response(const struct vjlink_effect_entry *entry,
                                  obs_data_t *response_data)
{
	struct vjlink_effect_audio_cfg cfg;
	vjlink_audio_routing_get(entry->id, &cfg);

	cJSON *root = cJSON_CreateObject();
	if (!root)
		return;
	cJSON_AddBoolToObject(root, "success", true);
	cJSON_AddStringToObject(root, "effect_id", entry->id);
	add_inputs_used(root, entry);

	cJSON *inputs = cJSON_AddObjectToObject(root, "inputs");
	for (int i = 0; inputs && i < VJLINK_IN_COUNT; i++) {
		cJSON *node = cJSON_AddObjectToObject(inputs,
			vjlink_route_input_name(i));
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "source",
			vjlink_react_source_name(cfg.inputs[i].source));
		cJSON_AddNumberToObject(node, "amount", cfg.inputs[i].amount);
	}

	/* Current list: the user's when set, else the effect's own */
	cJSON_AddBoolToObject(root, "reactions_custom", cfg.reactions_set);
	if (cfg.reactions_set) {
		cJSON *arr = cJSON_AddArrayToObject(root, "reactions");
		for (uint32_t i = 0; arr && i < cfg.reaction_count; i++) {
			const struct vjlink_reaction_cfg *x = &cfg.reactions[i];
			cJSON *node = cJSON_CreateObject();
			if (!node)
				continue;
			cJSON_AddStringToObject(node, "param", x->param);
			cJSON_AddStringToObject(node, "on",
			                        vjlink_react_source_name(x->source));
			cJSON_AddNumberToObject(node, "amount", x->amount);
			cJSON_AddStringToObject(node, "curve",
			                        vjlink_react_curve_name(x->curve));
			cJSON_AddNumberToObject(node, "smoothing", x->smoothing);
			cJSON_AddItemToArray(arr, node);
		}
	} else {
		add_reaction_list(root, "reactions", entry,
		                  entry->default_reactions,
		                  entry->default_reaction_count);
	}
	add_reaction_list(root, "default_reactions", entry,
	                  entry->default_reactions,
	                  entry->default_reaction_count);

	/* Params a reaction can drive */
	cJSON *params = cJSON_AddArrayToObject(root, "params");
	for (uint32_t i = 0; params && i < entry->param_count; i++) {
		const struct vjlink_param_def *p = &entry->params[i];
		if (p->hidden || (p->type != VJLINK_PARAM_FLOAT &&
		                  p->type != VJLINK_PARAM_INT))
			continue;
		if (!(p->max_val > p->min_val))
			continue;
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "name", p->name);
		cJSON_AddStringToObject(node, "label",
		                        p->label[0] ? p->label : p->name);
		cJSON_AddNumberToObject(node, "min", p->min_val);
		cJSON_AddNumberToObject(node, "max", p->max_val);
		cJSON_AddItemToArray(params, node);
	}

	char *json = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!json)
		return;
	obs_data_t *tmp = obs_data_create_from_json(json);
	cJSON_free(json);
	if (tmp) {
		obs_data_apply(response_data, tmp);
		obs_data_release(tmp);
	}
}

static void handle_get_effect_audio(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *id = obs_data_get_string(request_data, "effect_id");
	struct vjlink_effect_entry *entry =
		(id && *id) ? vjlink_effect_system_find(id) : NULL;
	if (!entry) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "unknown effect");
		return;
	}
	effect_audio_response(entry, response_data);
}

/* { effect_id, inputs: { kick: { source, amount } }, reactions: [...],
 *   reset_reactions: bool, reset: bool } - only given parts change */
static void handle_set_effect_audio(obs_data_t *request_data,
                                    obs_data_t *response_data, void *priv)
{
	UNUSED_PARAMETER(priv);
	const char *id = obs_data_get_string(request_data, "effect_id");
	struct vjlink_effect_entry *entry =
		(id && *id) ? vjlink_effect_system_find(id) : NULL;
	cJSON *req = cJSON_Parse(obs_data_get_json(request_data));
	if (!entry || !req) {
		cJSON_Delete(req);
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error",
		                    entry ? "bad request" : "unknown effect");
		return;
	}

	/* Patch the saved JSON form with the request, then parse it back:
	 * one place validates and clamps everything */
	struct vjlink_effect_audio_cfg cfg;
	vjlink_audio_routing_get(entry->id, &cfg);
	cJSON *cur = cJSON_IsTrue(cJSON_GetObjectItem(req, "reset"))
		? cJSON_CreateObject() : vjlink_effect_audio_cfg_to_json(&cfg);
	if (!cur) {
		cJSON_Delete(req);
		return;
	}
	if (!cJSON_GetObjectItem(cur, "inputs"))
		cJSON_AddObjectToObject(cur, "inputs");
	cJSON *cur_inputs = cJSON_GetObjectItem(cur, "inputs");
	cJSON *req_inputs = cJSON_GetObjectItem(req, "inputs");
	cJSON *node;
	cJSON_ArrayForEach(node, req_inputs) {
		if (!node->string || vjlink_route_input_parse(node->string) < 0)
			continue;
		cJSON_DeleteItemFromObject(cur_inputs, node->string);
		cJSON_AddItemToObject(cur_inputs, node->string,
		                      cJSON_Duplicate(node, true));
	}
	cJSON *req_reactions = cJSON_GetObjectItem(req, "reactions");
	if (cJSON_IsArray(req_reactions)) {
		cJSON_DeleteItemFromObject(cur, "reactions");
		cJSON_AddItemToObject(cur, "reactions",
		                      cJSON_Duplicate(req_reactions, true));
	}
	if (cJSON_IsTrue(cJSON_GetObjectItem(req, "reset_reactions")))
		cJSON_DeleteItemFromObject(cur, "reactions");

	vjlink_effect_audio_cfg_from_json(&cfg, entry->id, cur);
	cJSON_Delete(cur);
	cJSON_Delete(req);

	/* Drop reactions on params this effect does not have */
	uint32_t keep = 0;
	for (uint32_t i = 0; i < cfg.reaction_count; i++) {
		bool known = false;
		for (uint32_t p = 0; p < entry->param_count && !known; p++)
			known = strcmp(entry->params[p].name, cfg.reactions[i].param) == 0;
		if (known)
			cfg.reactions[keep++] = cfg.reactions[i];
	}
	cfg.reaction_count = keep;

	vjlink_audio_routing_set(&cfg);
	vjlink_state_request_save();
	effect_audio_response(entry, response_data);
}

/* --- Init / Shutdown --- */

static int g_request_count = 0;

/* Counts what was really registered so the log identifies the build */
static void register_request(const char *type, ws_request_cb_fn cb,
                             void *priv)
{
	if (vendor_request_register(g_vendor, type, cb, priv))
		g_request_count++;
}

static void register_all_requests(void)
{
	register_request("SetPreset",
	                 handle_set_preset, NULL);
	register_request("SetParam",
	                 handle_set_param, NULL);
	register_request("SetParams",
	                 handle_set_params, NULL);
	register_request("SetParamMappings",
	                 handle_set_param_mappings, NULL);
	register_request("SetBandFxControl",
	                 handle_set_band_fx_control, NULL);
	register_request("TestBandEffect",
	                 handle_test_band_effect, NULL);
	register_request("SetBandEdges",
	                 handle_set_band_edges, NULL);
	register_request("GetEffectAudio",
	                 handle_get_effect_audio, NULL);
	register_request("SetEffectAudio",
	                 handle_set_effect_audio, NULL);
	register_request("PrewarmEffects",
	                 handle_prewarm_effects, NULL);
	register_request("SetBandParams",
	                 handle_set_band_params, NULL);
	register_request("SetLogoMesh",
	                 handle_set_logo_mesh, NULL);
	register_request("NextPreset",
	                 handle_next_preset, NULL);
	register_request("PrevPreset",
	                 handle_prev_preset, NULL);
	register_request("TapBPM",
	                 handle_tap_bpm, NULL);
	register_request("Blackout",
	                 handle_blackout, NULL);
	register_request("GetState",
	                 handle_get_state, NULL);
	register_request("GetFullState",
	                 handle_get_full_state, NULL);
	register_request("SetFullState",
	                 handle_set_full_state, NULL);
	register_request("SaveState",
	                 handle_save_state, NULL);
	register_request("LoadState",
	                 handle_load_state, NULL);
	register_request("ListProfiles",
	                 handle_list_profiles, NULL);
	register_request("SaveProfileV2",
	                 handle_save_profile_v2, NULL);
	register_request("LoadProfileV2",
	                 handle_load_profile_v2, NULL);
	register_request("DeleteProfileV2",
	                 handle_delete_profile_v2, NULL);
	register_request("SetBandEffect",
	                 handle_set_band_effect, NULL);
	register_request("GetBandEffects",
	                 handle_get_band_effects, NULL);
	register_request("SetSourceTrigger",
	                 handle_set_source_trigger, NULL);
	register_request("GetSourceTriggers",
	                 handle_get_source_triggers, NULL);
	register_request("SetMediaLayer",
	                 handle_set_media_layer, NULL);
	register_request("GetMediaLayers",
	                 handle_get_media_layers, NULL);
	register_request("SetEffect",
	                 handle_set_effect_direct, NULL);
	register_request("GetSceneSources",
	                 handle_get_scene_sources, NULL);
	register_request("SetSensitivity",
	                 handle_set_sensitivity, NULL);
	register_request("SetAudioControls",
	                 handle_set_audio_controls, NULL);
	register_request("SetAudioResponse",
	                 handle_set_audio_response, NULL);
	register_request("SetChain",
	                 handle_set_chain, NULL);
	register_request("SetOscConfig",
	                 handle_set_osc_config, NULL);
	register_request("SetQuality",
	                 handle_set_quality, NULL);
	register_request("SetPalette",
	                 handle_set_palette, NULL);
	register_request("SetMacros",
	                 handle_set_macros, NULL);
	register_request("SetPadState",
	                 handle_set_pad_state, NULL);
	register_request("SetLogo",
	                 handle_set_logo, NULL);
	register_request("SetTransparentBg",
	                 handle_set_transparent_bg, NULL);
	register_request("SetDebugOverlay",
	                 handle_set_debug_overlay, NULL);
	register_request("SetBandParam",
	                 handle_set_band_param, NULL);
	register_request("SetBandOrder",
	                 handle_set_band_order, NULL);
}

void vjlink_websocket_init(void)
{
	blog(LOG_INFO, "[VJLink] obs-websocket vendor API check");

	/* Try to register vendor - obs-websocket may or may not be loaded yet */
	g_vendor = vendor_register("obs-vjlink");

	if (!g_vendor) {
		blog(LOG_INFO,
		     "[VJLink] obs-websocket not yet loaded, "
		     "will retry after all modules are loaded");
		return;
	}

	g_request_count = 0;
	register_all_requests();
	g_ws_available = true;

	blog(LOG_INFO,
	     "[VJLink] WebSocket vendor registered (%d request types)",
	     g_request_count);
}

/* Called after all OBS modules have loaded (from plugin post-load event) */
void vjlink_websocket_late_init(void)
{
	if (g_ws_available)
		return; /* Already registered */

	g_vendor = vendor_register("obs-vjlink");
	if (!g_vendor) {
		blog(LOG_INFO,
		     "[VJLink] obs-websocket vendor API not available "
		     "(commands will work via hotkeys only)");
		return;
	}

	g_request_count = 0;
	register_all_requests();
	g_ws_available = true;

	blog(LOG_INFO,
	     "[VJLink] WebSocket vendor registered late (%d request types)",
	     g_request_count);
}

void vjlink_websocket_shutdown(void)
{
	if (!g_ws_available || !g_vendor)
		return;

	/*
	 * During OBS shutdown (obs_shutdown → free_module), obs-websocket
	 * may already be unloaded before our plugin. Calling
	 * vendor_request_unregister would access freed memory in the
	 * obs-websocket proc handler, causing an access violation crash.
	 *
	 * Since OBS is shutting down anyway, it cleans up all vendor
	 * registrations automatically. We just null our pointers.
	 */
	g_vendor = NULL;
	g_ws_ph = NULL;
	g_ws_available = false;
	blog(LOG_INFO, "[VJLink] WebSocket vendor shutdown (skipped unregister - OBS handles cleanup)");
}
