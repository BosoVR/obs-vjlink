#include "vjlink_state.h"
#include "state_recovery.h"
#include "../vjlink_context.h"
#include "presets/cjson/cJSON.h"
#include "rendering/audio_routing.h"
#include "audio/band_edges.h"

#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

static struct vjlink_state g_state;

/* Everything the Web UI stores in the state that the backend schema
 * doesn't model (active effect, params, band slots, palette, macros,
 * logos, pads, mappings ...). Kept verbatim and written back on export -
 * before, parse_state() dropped it and the UI lost its whole setup on
 * every reload / OBS restart. */
static cJSON *g_ui_extra = NULL;

static const char *const k_schema_keys[] = {
	"schema_version", "ui_mode", "ai_mode", "strobe_safety",
	"strobe_rate_limit", "state_path", "audio_response", "chain",
	"audio_mappings", "band_slots", "pads", "profiles", "effect_audio",
	NULL
};

static bool is_schema_key(const char *key)
{
	for (int i = 0; key && k_schema_keys[i]; i++) {
		if (strcmp(key, k_schema_keys[i]) == 0)
			return true;
	}
	return false;
}
static char g_state_path[1024];
static bool g_initialized = false;

/* Serializes state file writes (WebSocket threads, UI thread, unload) */
static pthread_mutex_t g_save_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile bool g_save_dirty = false;
static volatile bool g_save_queued = false;
static uint64_t g_dirty_since_ns = 0;

#define STATE_SAVE_DELAY_NS 1000000000ULL

static void copy_string(char *dst, size_t dst_size, const char *src)
{
	if (!dst || dst_size == 0)
		return;

	if (!src)
		src = "";

	strncpy(dst, src, dst_size - 1);
	dst[dst_size - 1] = '\0';
}

static void set_default_state(void)
{
	memset(&g_state, 0, sizeof(g_state));
	g_state.schema_version = VJLINK_STATE_SCHEMA_VERSION;
	copy_string(g_state.ui_mode, sizeof(g_state.ui_mode), "basic");
	copy_string(g_state.ai_mode, sizeof(g_state.ai_mode), "off");
	g_state.strobe_safety = 1.0;
	g_state.strobe_rate_limit_hz = 0.0;
	copy_string(g_state.audio_response_profile,
	            sizeof(g_state.audio_response_profile), "balanced");
	g_state.audio_attack_rate = 0.65;
	g_state.audio_release_rate = 0.22;
	g_state.audio_raw_mix = 0.25;
	g_state.kick_onset_threshold = 0.05;
	g_state.snare_onset_threshold = 0.04;
	g_state.hat_onset_threshold = 0.04;
	g_state.onset_boost = 1.0;
	g_state.peak_decay_rate = 0.995;
	g_state.beat_gate_beats = 2.0;
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++)
		g_state.band_edges[i] = VJLINK_BAND_EDGES_DEFAULT[i];
}

static double clamp_double(double value, double min_value, double max_value)
{
	if (value < min_value)
		return min_value;
	if (value > max_value)
		return max_value;
	return value;
}

static void apply_audio_response_to_context(void)
{
	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx)
		return;

	copy_string(ctx->audio_response_profile,
	            sizeof(ctx->audio_response_profile),
	            g_state.audio_response_profile);
	ctx->audio_attack_rate = (float)clamp_double(g_state.audio_attack_rate,
	                                             0.01, 1.0);
	ctx->audio_release_rate = (float)clamp_double(g_state.audio_release_rate,
	                                              0.01, 0.80);
	ctx->audio_fall_rate = ctx->audio_release_rate;
	ctx->audio_raw_mix = (float)clamp_double(g_state.audio_raw_mix,
	                                         0.0, 1.0);
	ctx->kick_onset_threshold = (float)clamp_double(
		g_state.kick_onset_threshold, 0.0, 1.0);
	ctx->snare_onset_threshold = (float)clamp_double(
		g_state.snare_onset_threshold, 0.0, 1.0);
	ctx->hat_onset_threshold = (float)clamp_double(
		g_state.hat_onset_threshold, 0.0, 1.0);
	ctx->onset_boost = (float)clamp_double(g_state.onset_boost,
	                                       0.1, 4.0);
	ctx->peak_decay_rate = (float)clamp_double(g_state.peak_decay_rate,
	                                           0.80, 0.9999);
	ctx->beat_gate_beats = (float)clamp_double(g_state.beat_gate_beats,
	                                           0.0, 16.0);

	/* Crossovers: write the whole array, then bump the version so the
	 * audio engines re-map their FFT bins (only when something changed) */
	float edges[VJLINK_BAND_EDGE_COUNT];
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++)
		edges[i] = (float)g_state.band_edges[i];
	vjlink_band_edges_sanitize(edges, edges);
	bool edges_changed = false;
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++) {
		g_state.band_edges[i] = edges[i];
		if (ctx->band_edges_hz[i] != edges[i]) {
			ctx->band_edges_hz[i] = edges[i];
			edges_changed = true;
		}
	}
	if (edges_changed)
		ctx->band_edges_version++;
}

static void build_legacy_state_path(char *out, size_t out_size)
{
	char *anchor;

	out[0] = '\0';

	/* Legacy location: <module data dir>/state/vjlink_state_v2.json.
	 * Often unwritable (Program Files) - kept only for migration. */
	anchor = obs_module_file("web-ui/vjlink-control.html");
	if (!anchor)
		return;

	char *last_sep = strrchr(anchor, '/');
	if (!last_sep)
		last_sep = strrchr(anchor, '\\');
	if (last_sep)
		*last_sep = '\0';

	last_sep = strrchr(anchor, '/');
	if (!last_sep)
		last_sep = strrchr(anchor, '\\');
	if (last_sep)
		*last_sep = '\0';

	snprintf(out, out_size, "%s/state/vjlink_state_v2.json", anchor);
	bfree(anchor);
}

static void build_state_path(void)
{
	char *path;

	if (g_state_path[0])
		return;

	/* Prefer the per-user plugin config directory (%APPDATA%/obs-studio/
	 * plugin_config/obs-vjlink) - always writable, unlike the plugin
	 * data directory inside the OBS install. */
	path = obs_module_config_path("state/vjlink_state_v2.json");
	if (path) {
		copy_string(g_state_path, sizeof(g_state_path), path);
		bfree(path);
		return;
	}

	build_legacy_state_path(g_state_path, sizeof(g_state_path));
}

static bool ensure_state_dir(void)
{
	char dir[1024];
	char *last_sep;

	if (!g_state_path[0])
		return false;

	copy_string(dir, sizeof(dir), g_state_path);
	last_sep = strrchr(dir, '/');
	if (!last_sep)
		last_sep = strrchr(dir, '\\');
	if (!last_sep)
		return false;

	*last_sep = '\0';
	return os_mkdirs(dir) == MKDIR_SUCCESS || os_file_exists(dir);
}

static bool get_state_base_dir(char *out, size_t out_size)
{
	char *last_sep;

	if (!out || out_size == 0)
		return false;
	if (!g_state_path[0])
		build_state_path();
	if (!g_state_path[0])
		return false;

	copy_string(out, out_size, g_state_path);
	last_sep = strrchr(out, '/');
	if (!last_sep)
		last_sep = strrchr(out, '\\');
	if (!last_sep)
		return false;
	*last_sep = '\0';
	return true;
}

static void safe_profile_name(char *dst, size_t dst_size, const char *name)
{
	size_t out = 0;

	if (!dst || dst_size == 0)
		return;

	if (!name || !*name)
		name = "default";

	/* Keep the display name as the file name: UTF-8 (umlauts), spaces and
	 * punctuation stay, only characters Windows forbids in file names are
	 * replaced. Before, "Bühne 2" became "Bhne_2" and the list showed a
	 * different name than the one saved. */
	size_t i = 0;
	for (; name[i] && out + 1 < dst_size; i++) {
		unsigned char c = (unsigned char)name[i];
		if (c < 0x20 || strchr("\\/:*?\"<>|", c))
			dst[out++] = '_';
		else
			dst[out++] = (char)c;
	}
	/* Truncated: don't leave half a UTF-8 sequence at the end */
	if (name[i]) {
		while (out > 0 && ((unsigned char)dst[out - 1] & 0xC0) == 0x80)
			out--;
		if (out > 0 && (unsigned char)dst[out - 1] >= 0xC0)
			out--;
	}
	/* No trailing dots/spaces (invalid on Windows) */
	while (out > 0 && (dst[out - 1] == '.' || dst[out - 1] == ' '))
		out--;

	if (out == 0)
		dst[out++] = 'p';
	dst[out] = '\0';
}

static bool build_profile_path(const char *name, char *out, size_t out_size)
{
	char base[1024];
	char safe[128];
	char profile_dir[1024];

	if (!get_state_base_dir(base, sizeof(base)))
		return false;

	snprintf(profile_dir, sizeof(profile_dir), "%s/profiles", base);
	if (os_mkdirs(profile_dir) != MKDIR_SUCCESS &&
	    !os_file_exists(profile_dir)) {
		return false;
	}

	safe_profile_name(safe, sizeof(safe), name);
	snprintf(out, out_size, "%s/%s.json", profile_dir, safe);
	return true;
}

static cJSON *params_to_json(const struct vjlink_saved_param *params,
			     uint32_t count)
{
	cJSON *obj = cJSON_CreateObject();
	if (!obj)
		return NULL;

	for (uint32_t i = 0; i < count && i < VJLINK_STATE_MAX_PARAMS; i++)
		cJSON_AddNumberToObject(obj, params[i].name, params[i].value);

	return obj;
}

static cJSON *state_to_json(void)
{
	cJSON *root = cJSON_CreateObject();
	if (!root)
		return NULL;

	cJSON_AddNumberToObject(root, "schema_version", g_state.schema_version);
	cJSON_AddStringToObject(root, "ui_mode", g_state.ui_mode);
	cJSON_AddStringToObject(root, "ai_mode", g_state.ai_mode);
	cJSON_AddNumberToObject(root, "strobe_safety", g_state.strobe_safety);
	cJSON_AddNumberToObject(root, "strobe_rate_limit", g_state.strobe_rate_limit_hz);
	cJSON_AddStringToObject(root, "state_path", g_state_path);

	cJSON *audio_response = cJSON_AddObjectToObject(root, "audio_response");
	if (audio_response) {
		cJSON_AddStringToObject(audio_response, "profile",
		                        g_state.audio_response_profile);
		cJSON_AddNumberToObject(audio_response, "attack",
		                         g_state.audio_attack_rate);
		cJSON_AddNumberToObject(audio_response, "release",
		                         g_state.audio_release_rate);
		cJSON_AddNumberToObject(audio_response, "raw_mix",
		                         g_state.audio_raw_mix);
		cJSON_AddNumberToObject(audio_response, "kick_threshold",
		                         g_state.kick_onset_threshold);
		cJSON_AddNumberToObject(audio_response, "snare_threshold",
		                         g_state.snare_onset_threshold);
		cJSON_AddNumberToObject(audio_response, "hat_threshold",
		                         g_state.hat_onset_threshold);
		cJSON_AddNumberToObject(audio_response, "onset_boost",
		                         g_state.onset_boost);
		cJSON_AddNumberToObject(audio_response, "peak_decay",
		                         g_state.peak_decay_rate);
		cJSON_AddNumberToObject(audio_response, "beat_gate_beats",
		                         g_state.beat_gate_beats);
		cJSON *edges = cJSON_AddArrayToObject(audio_response,
		                                      "band_edges");
		for (int i = 0; edges && i < VJLINK_BAND_EDGE_COUNT; i++)
			cJSON_AddItemToArray(edges, cJSON_CreateNumber(
				g_state.band_edges[i]));
	}

	cJSON *chain = cJSON_AddArrayToObject(root, "chain");
	for (uint32_t i = 0;
	     chain && i < g_state.chain_count && i < VJLINK_STATE_MAX_CHAIN_SLOTS;
	     i++) {
		const struct vjlink_saved_chain_slot *slot = &g_state.chain[i];
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "effect_id", slot->effect_id);
		cJSON_AddBoolToObject(node, "enabled", slot->enabled);
		cJSON_AddNumberToObject(node, "blend_mode", slot->blend_mode);
		cJSON_AddNumberToObject(node, "blend_alpha", slot->blend_alpha);
		cJSON *params = params_to_json(slot->params, slot->param_count);
		if (params)
			cJSON_AddItemToObject(node, "params", params);
		cJSON_AddItemToArray(chain, node);
	}

	cJSON *audio = cJSON_AddArrayToObject(root, "audio_mappings");
	for (uint32_t i = 0; audio && i < g_state.audio_mapping_count &&
	     i < VJLINK_STATE_MAX_AUDIO_MAPPINGS; i++) {
		const struct vjlink_saved_audio_mapping *mapping =
			&g_state.audio_mappings[i];
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "target", mapping->target);
		cJSON_AddNumberToObject(node, "band", mapping->band);
		cJSON_AddNumberToObject(node, "amount", mapping->amount);
		cJSON_AddItemToArray(audio, node);
	}

	cJSON *bands = cJSON_AddArrayToObject(root, "band_slots");
	for (uint32_t i = 0; bands && i < g_state.band_slot_count &&
	     i < VJLINK_STATE_MAX_BAND_SLOTS; i++) {
		const struct vjlink_saved_band_slot *slot = &g_state.band_slots[i];
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddNumberToObject(node, "band", slot->band);
		cJSON_AddStringToObject(node, "effect_id", slot->effect_id);
		cJSON_AddBoolToObject(node, "enabled", slot->enabled);
		cJSON_AddNumberToObject(node, "threshold", slot->threshold);
		cJSON_AddNumberToObject(node, "intensity", slot->intensity);
		cJSON_AddNumberToObject(node, "attack", slot->attack);
		cJSON_AddNumberToObject(node, "release", slot->release);
		cJSON_AddNumberToObject(node, "hold", slot->hold);
		cJSON_AddItemToArray(bands, node);
	}

	cJSON *pads = cJSON_AddArrayToObject(root, "pads");
	for (uint32_t i = 0; pads && i < g_state.pad_count &&
	     i < VJLINK_STATE_MAX_PADS; i++) {
		const struct vjlink_saved_pad *pad = &g_state.pads[i];
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddNumberToObject(node, "index", pad->index);
		cJSON_AddStringToObject(node, "label", pad->label);
		cJSON_AddStringToObject(node, "action", pad->action);
		cJSON_AddStringToObject(node, "target", pad->target);
		cJSON_AddNumberToObject(node, "value", pad->value);
		cJSON_AddItemToArray(pads, node);
	}

	/* UI-owned fields, written back unchanged */
	if (g_ui_extra) {
		for (cJSON *it = g_ui_extra->child; it; it = it->next) {
			if (!it->string || cJSON_GetObjectItem(root, it->string))
				continue;
			cJSON *dup = cJSON_Duplicate(it, true);
			if (dup)
				cJSON_AddItemToObject(root, it->string, dup);
		}
	}

	cJSON *profiles = cJSON_AddArrayToObject(root, "profiles");
	for (uint32_t i = 0; profiles && i < g_state.profile_count &&
	     i < VJLINK_STATE_MAX_PROFILES; i++) {
		const struct vjlink_saved_profile *profile = &g_state.profiles[i];
		cJSON *node = cJSON_CreateObject();
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "id", profile->id);
		cJSON_AddStringToObject(node, "name", profile->name);
		cJSON_AddItemToArray(profiles, node);
	}

	/* The user's music routing per effect (inputs + reactions) */
	cJSON *effect_audio = vjlink_audio_routing_to_json();
	if (effect_audio)
		cJSON_AddItemToObject(root, "effect_audio", effect_audio);

	return root;
}

static void parse_params(cJSON *params, struct vjlink_saved_chain_slot *slot)
{
	uint32_t count = 0;
	cJSON *param;

	if (!cJSON_IsObject(params))
		return;

	for (param = params->child; param && count < VJLINK_STATE_MAX_PARAMS;
	     param = param->next) {
		if (!cJSON_IsNumber(param) || !param->string)
			continue;

		copy_string(slot->params[count].name,
			    sizeof(slot->params[count].name), param->string);
		slot->params[count].value = param->valuedouble;
		count++;
	}
	slot->param_count = count;
}

static void parse_state(cJSON *root)
{
	cJSON *item;

	set_default_state();

	/* Keep all UI-owned fields */
	if (g_ui_extra)
		cJSON_Delete(g_ui_extra);
	g_ui_extra = cJSON_CreateObject();
	for (cJSON *it = root->child; g_ui_extra && it; it = it->next) {
		if (!it->string || is_schema_key(it->string))
			continue;
		cJSON *dup = cJSON_Duplicate(it, true);
		if (dup)
			cJSON_AddItemToObject(g_ui_extra, it->string, dup);
	}

	item = cJSON_GetObjectItem(root, "ui_mode");
	if (cJSON_IsString(item))
		copy_string(g_state.ui_mode, sizeof(g_state.ui_mode),
			    item->valuestring);

	item = cJSON_GetObjectItem(root, "ai_mode");
	if (cJSON_IsString(item))
		copy_string(g_state.ai_mode, sizeof(g_state.ai_mode),
			    item->valuestring);

	item = cJSON_GetObjectItem(root, "strobe_safety");
	if (cJSON_IsNumber(item))
		g_state.strobe_safety = item->valuedouble;

	item = cJSON_GetObjectItem(root, "strobe_rate_limit");
	if (cJSON_IsNumber(item))
		g_state.strobe_rate_limit_hz = clamp_double(item->valuedouble, 0.0, 40.0);

	cJSON *audio_response = cJSON_GetObjectItem(root, "audio_response");
	if (cJSON_IsObject(audio_response)) {
		item = cJSON_GetObjectItem(audio_response, "profile");
		if (cJSON_IsString(item))
			copy_string(g_state.audio_response_profile,
			            sizeof(g_state.audio_response_profile),
			            item->valuestring);
		item = cJSON_GetObjectItem(audio_response, "attack");
		if (cJSON_IsNumber(item))
			g_state.audio_attack_rate = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "release");
		if (cJSON_IsNumber(item))
			g_state.audio_release_rate = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "raw_mix");
		if (cJSON_IsNumber(item))
			g_state.audio_raw_mix = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "kick_threshold");
		if (cJSON_IsNumber(item))
			g_state.kick_onset_threshold = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "snare_threshold");
		if (cJSON_IsNumber(item))
			g_state.snare_onset_threshold = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "hat_threshold");
		if (cJSON_IsNumber(item))
			g_state.hat_onset_threshold = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "onset_boost");
		if (cJSON_IsNumber(item))
			g_state.onset_boost = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "peak_decay");
		if (cJSON_IsNumber(item))
			g_state.peak_decay_rate = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "beat_gate_beats");
		if (cJSON_IsNumber(item))
			g_state.beat_gate_beats = item->valuedouble;
		item = cJSON_GetObjectItem(audio_response, "band_edges");
		if (cJSON_IsArray(item) &&
		    cJSON_GetArraySize(item) == VJLINK_BAND_EDGE_COUNT) {
			for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++) {
				cJSON *edge = cJSON_GetArrayItem(item, i);
				if (cJSON_IsNumber(edge))
					g_state.band_edges[i] = edge->valuedouble;
			}
		}
	}

	cJSON *chain = cJSON_GetObjectItem(root, "chain");
	if (cJSON_IsArray(chain)) {
		uint32_t count = 0;
		cJSON *node;
		cJSON_ArrayForEach(node, chain) {
			if (!cJSON_IsObject(node) ||
			    count >= VJLINK_STATE_MAX_CHAIN_SLOTS)
				continue;

			struct vjlink_saved_chain_slot *slot =
				&g_state.chain[count];
			item = cJSON_GetObjectItem(node, "effect_id");
			if (cJSON_IsString(item))
				copy_string(slot->effect_id,
					    sizeof(slot->effect_id),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "enabled");
			slot->enabled = !item || cJSON_IsTrue(item);
			item = cJSON_GetObjectItem(node, "blend_mode");
			slot->blend_mode = cJSON_IsNumber(item) ?
				item->valueint : 0;
			item = cJSON_GetObjectItem(node, "blend_alpha");
			slot->blend_alpha = cJSON_IsNumber(item) ?
				item->valuedouble : 1.0;
			parse_params(cJSON_GetObjectItem(node, "params"), slot);
			count++;
		}
		g_state.chain_count = count;
	}

	cJSON *audio = cJSON_GetObjectItem(root, "audio_mappings");
	if (cJSON_IsArray(audio)) {
		uint32_t count = 0;
		cJSON *node;
		cJSON_ArrayForEach(node, audio) {
			if (!cJSON_IsObject(node) ||
			    count >= VJLINK_STATE_MAX_AUDIO_MAPPINGS)
				continue;

			struct vjlink_saved_audio_mapping *mapping =
				&g_state.audio_mappings[count];
			item = cJSON_GetObjectItem(node, "target");
			if (cJSON_IsString(item))
				copy_string(mapping->target,
					    sizeof(mapping->target),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "band");
			mapping->band = cJSON_IsNumber(item) ? item->valueint : 0;
			item = cJSON_GetObjectItem(node, "amount");
			mapping->amount = cJSON_IsNumber(item) ?
				item->valuedouble : 0.0;
			count++;
		}
		g_state.audio_mapping_count = count;
	}

	cJSON *bands = cJSON_GetObjectItem(root, "band_slots");
	if (cJSON_IsArray(bands)) {
		uint32_t count = 0;
		cJSON *node;
		cJSON_ArrayForEach(node, bands) {
			if (!cJSON_IsObject(node) ||
			    count >= VJLINK_STATE_MAX_BAND_SLOTS)
				continue;

			struct vjlink_saved_band_slot *slot =
				&g_state.band_slots[count];
			item = cJSON_GetObjectItem(node, "band");
			slot->band = cJSON_IsNumber(item) ? item->valueint : 0;
			item = cJSON_GetObjectItem(node, "effect_id");
			if (cJSON_IsString(item))
				copy_string(slot->effect_id,
					    sizeof(slot->effect_id),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "enabled");
			slot->enabled = !item || cJSON_IsTrue(item);
			item = cJSON_GetObjectItem(node, "threshold");
			slot->threshold = cJSON_IsNumber(item) ?
				item->valuedouble : 0.0;
			item = cJSON_GetObjectItem(node, "intensity");
			slot->intensity = cJSON_IsNumber(item) ?
				item->valuedouble : 0.0;
			item = cJSON_GetObjectItem(node, "attack");
			slot->attack = cJSON_IsNumber(item) ?
				item->valuedouble : 0.65;
			item = cJSON_GetObjectItem(node, "release");
			slot->release = cJSON_IsNumber(item) ?
				item->valuedouble : 0.18;
			item = cJSON_GetObjectItem(node, "hold");
			slot->hold = cJSON_IsNumber(item) ?
				item->valuedouble : 6.0;
			count++;
		}
		g_state.band_slot_count = count;
	}

	cJSON *pads = cJSON_GetObjectItem(root, "pads");
	if (cJSON_IsArray(pads)) {
		uint32_t count = 0;
		cJSON *node;
		cJSON_ArrayForEach(node, pads) {
			if (!cJSON_IsObject(node) ||
			    count >= VJLINK_STATE_MAX_PADS)
				continue;

			struct vjlink_saved_pad *pad = &g_state.pads[count];
			item = cJSON_GetObjectItem(node, "index");
			pad->index = cJSON_IsNumber(item) ? item->valueint : 0;
			item = cJSON_GetObjectItem(node, "label");
			if (cJSON_IsString(item))
				copy_string(pad->label, sizeof(pad->label),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "action");
			if (cJSON_IsString(item))
				copy_string(pad->action, sizeof(pad->action),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "target");
			if (cJSON_IsString(item))
				copy_string(pad->target, sizeof(pad->target),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "value");
			pad->value = cJSON_IsNumber(item) ?
				item->valuedouble : 0.0;
			count++;
		}
		g_state.pad_count = count;
	}

	cJSON *profiles = cJSON_GetObjectItem(root, "profiles");
	if (cJSON_IsArray(profiles)) {
		uint32_t count = 0;
		cJSON *node;
		cJSON_ArrayForEach(node, profiles) {
			if (!cJSON_IsObject(node) ||
			    count >= VJLINK_STATE_MAX_PROFILES)
				continue;

			struct vjlink_saved_profile *profile =
				&g_state.profiles[count];
			item = cJSON_GetObjectItem(node, "id");
			if (cJSON_IsString(item))
				copy_string(profile->id, sizeof(profile->id),
					    item->valuestring);
			item = cJSON_GetObjectItem(node, "name");
			if (cJSON_IsString(item))
				copy_string(profile->name, sizeof(profile->name),
					    item->valuestring);
			count++;
		}
		g_state.profile_count = count;
	}

	apply_audio_response_to_context();

	/* Only replace the music routing when the state carries it: a UI
	 * state written before this existed must not wipe it */
	item = cJSON_GetObjectItem(root, "effect_audio");
	if (cJSON_IsObject(item))
		vjlink_audio_routing_from_json(item);

	/* Push strobe safety values live */
	{
		struct vjlink_context *ctx = vjlink_get_context();
		g_state.strobe_safety = clamp_double(g_state.strobe_safety, 0.0, 1.0);
		ctx->strobe_safety_max = (float)g_state.strobe_safety;
		ctx->strobe_rate_limit_hz =
			(float)clamp_double(g_state.strobe_rate_limit_hz, 0.0, 40.0);
		ctx->strobe_rate_limit_pending = true;
	}
}

bool vjlink_state_init(void)
{
	build_state_path();
	set_default_state();
	g_initialized = g_state_path[0] != '\0';

	if (!g_initialized)
		blog(LOG_WARNING, "[VJLink] State path could not be resolved");

	return g_initialized;
}

void vjlink_state_shutdown(void)
{
	if (g_ui_extra) {
		cJSON_Delete(g_ui_extra);
		g_ui_extra = NULL;
	}
	memset(&g_state, 0, sizeof(g_state));
	g_initialized = false;
}

static char *read_state_candidate(const char *path, void *opaque)
{
	UNUSED_PARAMETER(opaque);
	return os_quick_read_utf8_file(path);
}

static void release_state_candidate(char *json, void *opaque)
{
	UNUSED_PARAMETER(opaque);
	bfree(json);
}

static bool apply_state_candidate(const char *json, void *opaque)
{
	UNUSED_PARAMETER(opaque);
	return vjlink_state_apply_json(json);
}

bool vjlink_state_load_default(void)
{
	if (!g_initialized && !vjlink_state_init())
		return false;

	enum vjlink_state_recovery_source recovered =
		vjlink_state_load_recoverable(g_state_path, read_state_candidate,
					      release_state_candidate,
					      apply_state_candidate, NULL);
	if (recovered != VJLINK_STATE_RECOVERY_NONE) {
		if (recovered != VJLINK_STATE_RECOVERY_PRIMARY) {
			blog(LOG_WARNING,
			     "[VJLink] Recovered state from %s after an interrupted save",
			     recovered == VJLINK_STATE_RECOVERY_BACKUP ? ".bak" : ".tmp");
			return vjlink_state_save_default();
		}
		return true;
	}

	{
		/* Nothing at the config path yet: migrate a legacy state
		 * file from the plugin data dir if one exists. */
		char legacy_path[1024];
		build_legacy_state_path(legacy_path, sizeof(legacy_path));

		if (legacy_path[0] && os_file_exists(legacy_path)) {
			char *json = os_quick_read_utf8_file(legacy_path);
			if (json) {
				bool ok = vjlink_state_apply_json(json);
				bfree(json);
				if (ok)
					vjlink_state_save_default();
				return ok;
			}
		}

		set_default_state();
		return vjlink_state_save_default();
	}
}

/*
 * Atomic file write: writes to <path>.tmp first, rotates the previous
 * file to <path>.bak, then renames the temp file into place. A crash
 * mid-save can no longer destroy the previous good state - at worst
 * the .bak from the last successful save remains.
 */
static bool atomic_write_file(const char *path, const char *json)
{
	char tmp_path[1100];
	char bak_path[1100];
	FILE *file;
	size_t len;
	bool ok = false;

	if (!path || !json)
		return false;

	if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >=
	    (int)sizeof(tmp_path))
		return false;
	if (snprintf(bak_path, sizeof(bak_path), "%s.bak", path) >=
	    (int)sizeof(bak_path))
		return false;

	file = os_fopen(tmp_path, "wb");
	if (!file)
		return false;

	len = strlen(json);
	ok = fwrite(json, 1, len, file) == len;
	if (fclose(file) != 0)
		ok = false;

	if (!ok) {
		os_unlink(tmp_path);
		return false;
	}

	/* Rotate: target -> .bak, tmp -> target */
	os_unlink(bak_path);
	if (os_file_exists(path))
		os_rename(path, bak_path);

	if (os_rename(tmp_path, path) != 0) {
		/* Roll forward failed: restore the backup */
		if (os_file_exists(bak_path))
			os_rename(bak_path, path);
		return false;
	}

	return true;
}

bool vjlink_state_save_default(void)
{
	char *json = NULL;
	bool ok = false;

	if (!g_initialized && !vjlink_state_init())
		return false;

	pthread_mutex_lock(&g_save_mutex);
	g_save_dirty = false;

	if (ensure_state_dir() && vjlink_state_export_json(&json) && json)
		ok = atomic_write_file(g_state_path, json);

	pthread_mutex_unlock(&g_save_mutex);
	bfree(json);
	return ok;
}

static double json_num(cJSON *obj, const char *key, double def)
{
	cJSON *it = obj ? cJSON_GetObjectItem(obj, key) : NULL;
	return cJSON_IsNumber(it) ? it->valuedouble : def;
}

static const char *json_str(cJSON *obj, const char *key)
{
	cJSON *it = obj ? cJSON_GetObjectItem(obj, key) : NULL;
	return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

static float clampf01(double v)
{
	return (float)clamp_double(v, 0.0, 1.0);
}

void vjlink_state_restore_live(void)
{
	struct vjlink_context *ctx = vjlink_get_context();
	cJSON *ui = g_ui_extra;
	if (!ctx || !ui)
		return;

	/* Palette + Pro macros */
	cJSON *item = cJSON_GetObjectItem(ui, "palette_id");
	if (cJSON_IsNumber(item))
		ctx->palette_id = (int)clamp_double(item->valuedouble, 0, 5);
	cJSON *macros = cJSON_GetObjectItem(ui, "macros");
	if (cJSON_IsObject(macros)) {
		ctx->macro_energy = clampf01(json_num(macros, "energy", 0.5));
		ctx->macro_chaos = clampf01(json_num(macros, "chaos", 0.0));
		ctx->macro_speed = clampf01(json_num(macros, "speed", 0.5));
		ctx->macro_color = clampf01(json_num(macros, "color", 0.5));
		ctx->macro_react = clampf01(json_num(macros, "react", 0.5));
	}

	/* Audio gain + band sensitivity */
	item = cJSON_GetObjectItem(ui, "audio_master_gain");
	if (cJSON_IsNumber(item))
		ctx->audio_master_gain = (float)clamp_double(item->valuedouble, 0.01, 5.0);
	item = cJSON_GetObjectItem(ui, "audio_auto_level");
	if (cJSON_IsBool(item))
		ctx->audio_auto_level = cJSON_IsTrue(item);
	cJSON *sens = cJSON_GetObjectItem(ui, "band_sensitivity");
	if (cJSON_IsArray(sens)) {
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			cJSON *v = cJSON_GetArrayItem(sens, i);
			if (cJSON_IsNumber(v))
				ctx->band_sensitivity[i] = (float)clamp_double(v->valuedouble, 0.0, 5.0);
		}
	}

	/* GPU quality */
	item = cJSON_GetObjectItem(ui, "gpu_quality");
	if (cJSON_IsNumber(item))
		ctx->gpu_quality = (int)clamp_double(item->valuedouble, 0, 2);

	/* Toggles (applied by the compositor on its next frame) */
	item = cJSON_GetObjectItem(ui, "transparent_bg");
	if (cJSON_IsBool(item)) {
		ctx->pending_transparent_bg = cJSON_IsTrue(item);
		ctx->transparent_bg_pending = true;
	}
	item = cJSON_GetObjectItem(ui, "debug_overlay");
	if (cJSON_IsBool(item)) {
		ctx->pending_debug_overlay = cJSON_IsTrue(item);
		ctx->debug_overlay_pending = true;
	}

	/* Logos */
	{
		const char *keys[3] = {"logo_path", "logo_path2", "logo_path3"};
		char *dst[3] = {ctx->pending_logo_path, ctx->pending_logo_path2,
		                ctx->pending_logo_path3};
		volatile bool *flag[3] = {&ctx->logo_pending, &ctx->logo_pending2,
		                          &ctx->logo_pending3};
		for (int i = 0; i < 3; i++) {
			const char *p = json_str(ui, keys[i]);
			if (!p || !*p)
				continue;
			copy_string(dst[i], sizeof(ctx->pending_logo_path), p);
			*flag[i] = true;
		}
	}

	/* Effect chain (Pro stack) or single active effect + its params */
	cJSON *chain = cJSON_GetObjectItem(ui, "effect_chain");
	int chain_n = 0;
	pthread_mutex_lock(&ctx->mutex);
	if (cJSON_IsArray(chain)) {
		cJSON *node;
		cJSON_ArrayForEach(node, chain) {
			const char *id = json_str(node, "effect");
			if (!id) id = json_str(node, "effect_id");
			if (!id || !*id || chain_n >= VJLINK_MAX_CHAIN)
				continue;
			copy_string(ctx->pending_chain[chain_n].effect_id,
			            sizeof(ctx->pending_chain[chain_n].effect_id), id);
			ctx->pending_chain[chain_n].blend_mode =
				(int)clamp_double(json_num(node, "blend", json_num(node, "blend_mode", 0)), 0, 3);
			ctx->pending_chain[chain_n].blend_alpha =
				clampf01(json_num(node, "alpha", json_num(node, "blend_alpha", 1.0)));
			chain_n++;
		}
	}
	const char *active = json_str(ui, "active_effect");
	if (chain_n < 2 && active && *active) {
		/* Single effect: a one-slot chain with the saved effect */
		copy_string(ctx->pending_chain[0].effect_id,
		            sizeof(ctx->pending_chain[0].effect_id), active);
		ctx->pending_chain[0].blend_mode = 0;
		ctx->pending_chain[0].blend_alpha = 1.0f;
		chain_n = 1;
	}
	if (chain_n > 0) {
		ctx->pending_chain_count = chain_n;
		ctx->pending_chain_replace = true;
	}

	/* Band slots */
	cJSON *bands = cJSON_GetObjectItem(ui, "bands");
	if (cJSON_IsArray(bands)) {
		for (int b = 0; b < VJLINK_NUM_BANDS; b++) {
			cJSON *bs = cJSON_GetArrayItem(bands, b);
			memset(&ctx->restore_bands[b], 0, sizeof(ctx->restore_bands[b]));
			if (!cJSON_IsObject(bs))
				continue;
			const char *eff = json_str(bs, "effect");
			copy_string(ctx->restore_bands[b].effect_id,
			            sizeof(ctx->restore_bands[b].effect_id), eff ? eff : "");
			ctx->restore_bands[b].threshold = clampf01(json_num(bs, "threshold", 0.3));
			ctx->restore_bands[b].intensity = (float)clamp_double(json_num(bs, "intensity", 1.0), 0, 2);
			ctx->restore_bands[b].attack = (float)clamp_double(json_num(bs, "attack", 0.65), 0.01, 1);
			ctx->restore_bands[b].release = (float)clamp_double(json_num(bs, "release", 0.18), 0.01, 1);
			ctx->restore_bands[b].hold = (float)clamp_double(json_num(bs, "hold", 6), 0, 60);
			ctx->restore_bands[b].blend_mode = (int)clamp_double(json_num(bs, "blend_mode", 1), 0, 3);
			ctx->restore_bands[b].blend_alpha = clampf01(json_num(bs, "blend_alpha", 1.0));
			cJSON *pc = cJSON_GetObjectItem(bs, "paramCache");
			int n = 0;
			for (cJSON *p = pc ? pc->child : NULL; p && n < VJLINK_RESTORE_BAND_PARAMS; p = p->next) {
				if (!p->string || p->string[0] == '_' || !cJSON_IsNumber(p))
					continue;
				copy_string(ctx->restore_bands[b].params[n].name,
				            sizeof(ctx->restore_bands[b].params[n].name), p->string);
				ctx->restore_bands[b].params[n].value = (float)p->valuedouble;
				n++;
			}
			ctx->restore_bands[b].param_count = n;
		}
		ctx->restore_bands_pending = true;
	}
	pthread_mutex_unlock(&ctx->mutex);

	/* Main effect params (slot 0) - queued after the chain */
	cJSON *mp = cJSON_GetObjectItem(ui, "main_params");
	if (chain_n > 0 && cJSON_IsObject(mp)) {
		for (cJSON *p = mp->child; p; p = p->next) {
			if (p->string && p->string[0] != '_' && cJSON_IsNumber(p))
				vjlink_queue_param(0, p->string, (float)p->valuedouble);
		}
	}

	/* Compile the restored show's effects ahead of the first frame */
	for (int i = 0; i < chain_n; i++)
		vjlink_queue_prewarm(ctx->pending_chain[i].effect_id);
	for (int b = 0; b < VJLINK_NUM_BANDS; b++)
		vjlink_queue_prewarm(ctx->restore_bands[b].effect_id);

	blog(LOG_INFO, "[VJLink] Restored live state (chain %d, palette %d)",
	     chain_n, ctx->palette_id);
}

void vjlink_state_request_save(void)
{
	pthread_mutex_lock(&g_save_mutex);
	if (!g_save_dirty) {
		g_save_dirty = true;
		g_dirty_since_ns = os_gettime_ns();
	}
	pthread_mutex_unlock(&g_save_mutex);
}

static void save_task(void *param)
{
	UNUSED_PARAMETER(param);
	g_save_queued = false;
	if (g_save_dirty && !vjlink_state_save_default())
		blog(LOG_WARNING, "[VJLink] Deferred state save failed");
}

void vjlink_state_tick(void)
{
	if (!g_save_dirty || g_save_queued)
		return;
	if (os_gettime_ns() - g_dirty_since_ns < STATE_SAVE_DELAY_NS)
		return;

	/* Write on the UI thread, not the graphics thread */
	g_save_queued = true;
	obs_queue_task(OBS_TASK_UI, save_task, NULL, false);
}

bool vjlink_state_export_json(char **out_json)
{
	cJSON *root;
	char *printed;

	if (!out_json)
		return false;
	*out_json = NULL;

	root = state_to_json();
	if (!root)
		return false;

	printed = cJSON_Print(root);
	cJSON_Delete(root);
	if (!printed)
		return false;

	*out_json = bstrdup(printed);
	cJSON_free(printed);
	return *out_json != NULL;
}

bool vjlink_state_apply_json(const char *json)
{
	cJSON *root;
	cJSON *schema;

	if (!json || !*json)
		return false;

	root = cJSON_Parse(json);
	if (!root)
		return false;

	schema = cJSON_GetObjectItem(root, "schema_version");
	if (cJSON_IsNumber(schema) &&
	    schema->valueint > VJLINK_STATE_SCHEMA_VERSION) {
		/* Written by a newer plugin version: refuse instead of
		 * misinterpreting unknown fields. */
		cJSON_Delete(root);
		return false;
	}

	parse_state(root);
	cJSON_Delete(root);
	return true;
}

const char *vjlink_state_get_path(void)
{
	if (!g_state_path[0])
		build_state_path();
	return g_state_path;
}

bool vjlink_state_save_profile(const char *name, const char *json)
{
	char path[1024];

	if (!json || !*json)
		return false;
	if (!build_profile_path(name, path, sizeof(path)))
		return false;

	return atomic_write_file(path, json);
}

bool vjlink_state_load_profile(const char *name, char **out_json)
{
	char path[1024];
	char *json;

	if (!out_json)
		return false;
	*out_json = NULL;
	if (!build_profile_path(name, path, sizeof(path)))
		return false;

	json = os_quick_read_utf8_file(path);
	if (!json)
		return false;

	*out_json = bstrdup(json);
	bfree(json);
	return *out_json != NULL;
}

bool vjlink_state_delete_profile(const char *name)
{
	char path[1024];

	if (!build_profile_path(name, path, sizeof(path)))
		return false;
	return os_unlink(path) == 0;
}

bool vjlink_state_list_profiles(char ***out_names, uint32_t *out_count)
{
	char base[1024];
	char profile_dir[1024];
	os_dir_t *dir;
	struct os_dirent *ent;
	char **names = NULL;
	uint32_t count = 0;
	uint32_t capacity = 0;

	if (!out_names || !out_count)
		return false;
	*out_names = NULL;
	*out_count = 0;

	if (!get_state_base_dir(base, sizeof(base)))
		return false;
	snprintf(profile_dir, sizeof(profile_dir), "%s/profiles", base);

	dir = os_opendir(profile_dir);
	if (!dir)
		return true;

	while ((ent = os_readdir(dir)) != NULL) {
		const char *ext;
		size_t len;
		char clean[128];

		if (ent->directory)
			continue;
		ext = strrchr(ent->d_name, '.');
		if (!ext || strcmp(ext, ".json") != 0)
			continue;

		if (count >= capacity) {
			uint32_t new_capacity = capacity ? capacity * 2 : 8;
			char **new_names = brealloc(names,
			                            sizeof(char *) * new_capacity);
			if (!new_names)
				break;
			names = new_names;
			capacity = new_capacity;
		}

		len = (size_t)(ext - ent->d_name);
		if (len >= sizeof(clean))
			len = sizeof(clean) - 1;
		memcpy(clean, ent->d_name, len);
		clean[len] = '\0';
		names[count] = bstrdup(clean);
		if (names[count])
			count++;
	}

	os_closedir(dir);
	*out_names = names;
	*out_count = count;
	return true;
}

void vjlink_state_free_profile_list(char **names, uint32_t count)
{
	if (!names)
		return;
	for (uint32_t i = 0; i < count; i++)
		bfree(names[i]);
	bfree(names);
}

void vjlink_state_set_strobe(double safety, double rate_limit_hz)
{
	if (!g_initialized)
		vjlink_state_init();

	g_state.strobe_safety = clamp_double(safety, 0.0, 1.0);
	g_state.strobe_rate_limit_hz = clamp_double(rate_limit_hz, 0.0, 40.0);
}

void vjlink_state_set_audio_response(const char *profile, double attack,
                                     double release, double raw_mix,
                                     double kick_threshold,
                                     double snare_threshold,
                                     double hat_threshold,
                                     double onset_boost,
                                     double peak_decay)
{
	if (!g_initialized)
		vjlink_state_init();

	copy_string(g_state.audio_response_profile,
	            sizeof(g_state.audio_response_profile),
	            (profile && *profile) ? profile : "manual");
	g_state.audio_attack_rate = clamp_double(attack, 0.01, 1.0);
	g_state.audio_release_rate = clamp_double(release, 0.01, 0.80);
	g_state.audio_raw_mix = clamp_double(raw_mix, 0.0, 1.0);
	g_state.kick_onset_threshold = clamp_double(kick_threshold, 0.0, 1.0);
	g_state.snare_onset_threshold = clamp_double(snare_threshold, 0.0, 1.0);
	g_state.hat_onset_threshold = clamp_double(hat_threshold, 0.0, 1.0);
	g_state.onset_boost = clamp_double(onset_boost, 0.1, 4.0);
	g_state.peak_decay_rate = clamp_double(peak_decay, 0.80, 0.9999);
	apply_audio_response_to_context();
}

void vjlink_state_set_beat_gate(double beats)
{
	if (!g_initialized)
		vjlink_state_init();

	g_state.beat_gate_beats = clamp_double(beats, 0.0, 16.0);
	apply_audio_response_to_context();
}

void vjlink_state_set_band_edges(const double *edges)
{
	if (!g_initialized)
		vjlink_state_init();

	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++)
		g_state.band_edges[i] = edges ? edges[i]
		                              : VJLINK_BAND_EDGES_DEFAULT[i];
	apply_audio_response_to_context();
}
