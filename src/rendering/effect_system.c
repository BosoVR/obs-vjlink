#include "effect_system.h"
#include "effect_load_guard.h"
#include "audio/audio_texture.h"
#include "presets/cjson/cJSON.h"
#include <obs-module.h>
#include <graphics/matrix4.h>
#include <graphics/image-file.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#ifdef _WIN32
#include <sys/types.h>
#include <sys/stat.h>
#define os_stat _stat
#define os_stat_t struct _stat
#else
#include <sys/stat.h>
#define os_stat stat
#define os_stat_t struct stat
#endif

/* Global effect registry */
static struct vjlink_effect_entry g_effects[VJLINK_MAX_REGISTERED_EFFECTS];
static uint32_t g_effect_count = 0;
static bool g_initialized = false;

/* 1x1 fallback texture so unbound texture2d params don't block draws */
static gs_texture_t *g_fallback_tex = NULL;
static gs_image_file_t g_halo_font_image;
static bool g_halo_font_attempted = false;
static gs_image_file_t g_halo_damage_image;
static bool g_halo_damage_attempted = false;
static gs_image_file_t g_halo_motion_image;
static bool g_halo_motion_attempted = false;
static gs_image_file_t g_code_font_image;
static bool g_code_font_attempted = false;

static gs_texture_t *halo_font_texture(void)
{
	if (!g_halo_font_attempted) {
		g_halo_font_attempted = true;
		char *path = obs_module_file("effects/assets/halo_serif_atlas.png");
		if (path) {
			gs_image_file_init(&g_halo_font_image, path);
			if (g_halo_font_image.loaded)
				gs_image_file_init_texture(&g_halo_font_image);
			blog(g_halo_font_image.texture ? LOG_INFO : LOG_WARNING,
			     "[VJLink] Halo font atlas %s: decoded=%d gpu=%d",
			     path, g_halo_font_image.loaded != 0,
			     g_halo_font_image.texture != NULL);
			bfree(path);
		} else {
			blog(LOG_WARNING, "[VJLink] Halo font atlas path unavailable");
		}
	}
	return g_halo_font_image.texture;
}

/* Monospace ASCII 32..126 atlas (tools/build_code_font_atlas.ps1), bound
 * to any effect that declares code_font_tex. */
static gs_texture_t *code_font_texture(void)
{
	if (!g_code_font_attempted) {
		g_code_font_attempted = true;
		char *path = obs_module_file("effects/assets/code_mono_atlas.png");
		if (path) {
			gs_image_file_init(&g_code_font_image, path);
			if (g_code_font_image.loaded)
				gs_image_file_init_texture(&g_code_font_image);
			blog(g_code_font_image.texture ? LOG_INFO : LOG_WARNING,
			     "[VJLink] Code font atlas %s: decoded=%d gpu=%d",
			     path, g_code_font_image.loaded != 0,
			     g_code_font_image.texture != NULL);
			bfree(path);
		} else {
			blog(LOG_WARNING, "[VJLink] Code font atlas path unavailable");
		}
	}
	return g_code_font_image.texture;
}

static gs_texture_t *halo_damage_texture(void)
{
	if (!g_halo_damage_attempted) {
		g_halo_damage_attempted = true;
		char *path = obs_module_file("effects/assets/halo_damage.png");
		if (path) {
			gs_image_file_init(&g_halo_damage_image, path);
			if (g_halo_damage_image.loaded)
				gs_image_file_init_texture(&g_halo_damage_image);
			blog(g_halo_damage_image.texture ? LOG_INFO : LOG_WARNING,
			     "[VJLink] Halo damage atlas %s: decoded=%d gpu=%d",
			     path, g_halo_damage_image.loaded != 0,
			     g_halo_damage_image.texture != NULL);
			bfree(path);
		} else {
			blog(LOG_WARNING, "[VJLink] Halo damage atlas path unavailable");
		}
	}
	return g_halo_damage_image.texture;
}

static gs_texture_t *halo_motion_texture(void)
{
	if (!g_halo_motion_attempted) {
		g_halo_motion_attempted = true;
		char *path = obs_module_file("effects/assets/halo_motion_atlas.png");
		if (path) {
			gs_image_file_init(&g_halo_motion_image, path);
			if (g_halo_motion_image.loaded)
				gs_image_file_init_texture(&g_halo_motion_image);
			blog(g_halo_motion_image.texture ? LOG_INFO : LOG_WARNING,
			     "[VJLink] Halo motion atlas %s: decoded=%d gpu=%d",
			     path, g_halo_motion_image.loaded != 0,
			     g_halo_motion_image.texture != NULL);
			bfree(path);
		} else {
			blog(LOG_WARNING, "[VJLink] Halo motion atlas path unavailable");
		}
	}
	return g_halo_motion_image.texture;
}

/* Effect category subdirectories to scan */
static const char *effect_categories[] = {
	"tunnel", "plasma", "particles", "fractal",
	"geometric", "glitch", "retro", "audio_viz",
	"postprocess", "3d", "flash", "claude_test", "codex_test", "common",
	NULL
};

static void register_effect(const char *id, const char *name,
                            const char *category, const char *path)
{
	if (g_effect_count >= VJLINK_MAX_REGISTERED_EFFECTS) {
		blog(LOG_WARNING, "[VJLink] Effect registry full, skipping: %s", id);
		return;
	}

	struct vjlink_effect_entry *entry = &g_effects[g_effect_count];
	memset(entry, 0, sizeof(*entry));

	strncpy(entry->id, id, sizeof(entry->id) - 1);
	strncpy(entry->name, name, sizeof(entry->name) - 1);
	strncpy(entry->category, category, sizeof(entry->category) - 1);
	strncpy(entry->effect_path, path, sizeof(entry->effect_path) - 1);

	g_effect_count++;
	blog(LOG_INFO, "[VJLink] Registered effect: %s (%s) [%s]", id, name, category);
}

static enum vjlink_param_type parse_param_type(const char *type_str)
{
	if (!type_str) return VJLINK_PARAM_FLOAT;
	if (strcmp(type_str, "float") == 0) return VJLINK_PARAM_FLOAT;
	if (strcmp(type_str, "int") == 0) return VJLINK_PARAM_INT;
	if (strcmp(type_str, "bool") == 0) return VJLINK_PARAM_BOOL;
	if (strcmp(type_str, "color") == 0) return VJLINK_PARAM_COLOR;
	if (strcmp(type_str, "vec2") == 0) return VJLINK_PARAM_VEC2;
	if (strcmp(type_str, "vec4") == 0) return VJLINK_PARAM_VEC4;
	return VJLINK_PARAM_FLOAT;
}

static bool is_internal_param_name(const char *n)
{
	static const char *const internal[] = {
		"input_tex", "image", "prev_tex", "audio_tex", "has_input_source",
		"rms", "chronotensity", "band_activation", "pad_trigger",
		"pad_velocity", "media_tex", "audio_bands_norm",
		"audio_beat_pulse", "audio_energy", "audio_brightness",
		"audio_trend", "audio_drop", NULL
	};
	for (int i = 0; internal[i]; i++)
		if (strcmp(n, internal[i]) == 0)
			return true;
	/* text_char_N, ringN_char_M */
	if (strncmp(n, "text_char_", 10) == 0)
		return true;
	if (strncmp(n, "ring", 4) == 0 && strstr(n, "_char_"))
		return true;
	return false;
}

static int find_param_index(const struct vjlink_effect_entry *entry,
                            const char *name)
{
	for (uint32_t i = 0; name && i < entry->param_count; i++)
		if (strcmp(entry->params[i].name, name) == 0)
			return (int)i;
	return -1;
}

static int parse_reaction_source(const char *s)
{
	return vjlink_react_source_parse(s);
}

static int parse_reaction_curve(const cJSON *c)
{
	if (cJSON_IsNumber(c))
		return c->valueint;
	if (cJSON_IsString(c)) {
		if (!strcmp(c->valuestring, "punch")) return 1;
		if (!strcmp(c->valuestring, "soft")) return 2;
		if (!strcmp(c->valuestring, "gate")) return 3;
		if (!strcmp(c->valuestring, "stomp")) return 4;
	}
	return 0;
}

/* "reactions": [ { "on": "kick", "param": "distortion", "amount": 0.25,
 *                  "curve": "punch", "smoothing": 0.2 }, ... ] */
static void parse_reactions(struct vjlink_effect_entry *entry, cJSON *root)
{
	entry->reaction_count = 0;
	entry->drive_index = find_param_index(entry, "audio_drive");
	if (entry->drive_index < 0)
		entry->drive_index = find_param_index(entry, "audio_react");
	if (entry->drive_index < 0)
		entry->drive_index = find_param_index(entry, "audio_reactivity");

	cJSON *list = cJSON_GetObjectItem(root, "reactions");
	cJSON *r;
	cJSON_ArrayForEach(r, list) {
		if (entry->reaction_count >= VJLINK_MAX_REACTIONS)
			break;
		cJSON *on = cJSON_GetObjectItem(r, "on");
		cJSON *param = cJSON_GetObjectItem(r, "param");
		int src = parse_reaction_source(cJSON_GetStringValue(on));
		int pi = find_param_index(entry, cJSON_GetStringValue(param));
		if (src < 0 || pi < 0) {
			blog(LOG_WARNING, "[VJLink] '%s': ignoring reaction %s -> %s",
			     entry->id, cJSON_GetStringValue(on) ? cJSON_GetStringValue(on) : "?",
			     cJSON_GetStringValue(param) ? cJSON_GetStringValue(param) : "?");
			continue;
		}
		struct vjlink_reaction *x = &entry->reactions[entry->reaction_count++];
		memset(x, 0, sizeof(*x));
		x->param_index = pi;
		x->source = src;
		cJSON *amount = cJSON_GetObjectItem(r, "amount");
		x->amount = cJSON_IsNumber(amount) ? (float)amount->valuedouble : 0.25f;
		x->curve = parse_reaction_curve(cJSON_GetObjectItem(r, "curve"));
		cJSON *sm = cJSON_GetObjectItem(r, "smoothing");
		x->smoothing = cJSON_IsNumber(sm) ? (float)sm->valuedouble : 0.0f;
	}

	/* Keep the metadata list as the default the user can return to;
	 * the user's routing is applied again on the next bind */
	memcpy(entry->default_reactions, entry->reactions,
	       sizeof(entry->default_reactions));
	entry->default_reaction_count = entry->reaction_count;
	entry->routing_version = 0;
}

/* Re-reads the user's music routing for this effect when it changed
 * (audio_routing_store bumps a version on every change) */
static void refresh_audio_routing(struct vjlink_effect_entry *entry)
{
	uint32_t version = vjlink_audio_routing_version();
	if (entry->routing_version == version)
		return;
	entry->routing_version = version;

	struct vjlink_effect_audio_cfg cfg;
	vjlink_audio_routing_get(entry->id, &cfg);
	memcpy(entry->routes, cfg.inputs, sizeof(entry->routes));

	if (!cfg.reactions_set) {
		memcpy(entry->reactions, entry->default_reactions,
		       sizeof(entry->reactions));
		entry->reaction_count = entry->default_reaction_count;
		return;
	}
	entry->reaction_count = 0;
	for (uint32_t i = 0; i < cfg.reaction_count; i++) {
		const struct vjlink_reaction_cfg *c = &cfg.reactions[i];
		int pi = find_param_index(entry, c->param);
		if (pi < 0 || c->source < 0 || c->source >= VJLINK_REACT_COUNT)
			continue;
		struct vjlink_reaction *x = &entry->reactions[entry->reaction_count++];
		memset(x, 0, sizeof(*x));
		x->param_index = pi;
		x->source = c->source;
		x->amount = c->amount;
		x->curve = c->curve;
		x->smoothing = c->smoothing;
	}
}

static void load_effect_metadata(struct vjlink_effect_entry *entry)
{
	/* Build path: <module_data>/effects_meta/<id>.json
	 * For flash effects, try effects_meta/flash/<id>.json first */
	char *base_path = obs_module_file("effects_meta");
	if (!base_path)
		return;

	struct dstr json_path = {0};

	/* Try category subdirectory first (for flash effects) */
	dstr_printf(&json_path, "%s/%s/%s.json", base_path, entry->category, entry->id);

	char *json_data = os_quick_read_utf8_file(json_path.array);
	if (!json_data) {
		/* Try flat directory */
		dstr_printf(&json_path, "%s/%s.json", base_path, entry->id);
		json_data = os_quick_read_utf8_file(json_path.array);
	}

	dstr_free(&json_path);
	bfree(base_path);

	if (!json_data)
		return;

	cJSON *root = cJSON_Parse(json_data);
	bfree(json_data);
	if (!root)
		return;

	memset(entry->params, 0, sizeof(entry->params));
	memset(entry->param_handles, 0, sizeof(entry->param_handles));
	entry->param_count = 0;

	/* Override display name if present */
	cJSON *name_item = cJSON_GetObjectItem(root, "name");
	if (name_item && name_item->valuestring)
		strncpy(entry->name, name_item->valuestring,
		        sizeof(entry->name) - 1);

	/* Parse parameters */
	cJSON *params = cJSON_GetObjectItem(root, "params");
	if (params && cJSON_IsArray(params)) {
		int count = cJSON_GetArraySize(params);
		if (count > VJLINK_MAX_PARAMS)
			count = VJLINK_MAX_PARAMS;

		for (int i = 0; i < count; i++) {
			cJSON *p = cJSON_GetArrayItem(params, i);
			if (!p) continue;

			struct vjlink_param_def *def = &entry->params[i];

			cJSON *pid = cJSON_GetObjectItem(p, "id");
			cJSON *pname = cJSON_GetObjectItem(p, "name");
			cJSON *plabel = cJSON_GetObjectItem(p, "label");
			cJSON *ptype = cJSON_GetObjectItem(p, "type");
			cJSON *pdefault = cJSON_GetObjectItem(p, "default");
			cJSON *pmin = cJSON_GetObjectItem(p, "min");
			cJSON *pmax = cJSON_GetObjectItem(p, "max");
			cJSON *pstep = cJSON_GetObjectItem(p, "step");

			/*
			 * Handle two JSON schemas:
			 *   Schema A: "id"=uniform, "name"=display
			 *   Schema B: "name"=uniform, "label"=display
			 * Prefer "id" for uniform name (Schema A),
			 * fall back to "name" (Schema B).
			 */
			const char *uniform_name = NULL;
			const char *display_label = NULL;

			if (pid && pid->valuestring) {
				/* Schema A */
				uniform_name = pid->valuestring;
				display_label = (pname && pname->valuestring)
					? pname->valuestring : pid->valuestring;
			} else if (pname && pname->valuestring) {
				/* Schema B */
				uniform_name = pname->valuestring;
				display_label = (plabel && plabel->valuestring)
					? plabel->valuestring : pname->valuestring;
			}

			if (uniform_name)
				strncpy(def->name, uniform_name,
				        sizeof(def->name) - 1);
			if (display_label)
				strncpy(def->label, display_label,
				        sizeof(def->label) - 1);

			def->type = parse_param_type(
				ptype ? ptype->valuestring : NULL);

			if (pdefault)
				def->default_val[0] = (float)pdefault->valuedouble;
			if (pmin)
				def->min_val = (float)pmin->valuedouble;
			if (pmax)
				def->max_val = (float)pmax->valuedouble;
			if (pstep)
				def->step = (float)pstep->valuedouble;

			/* Same rules as the Web UI: metadata "hidden" and the
			 * per-character text uniforms are not user sliders */
			cJSON *phidden = cJSON_GetObjectItem(p, "hidden");
			def->hidden = cJSON_IsTrue(phidden) || is_internal_param_name(def->name);
		}
		entry->param_count = (uint32_t)count;
	}

	parse_reactions(entry, root);

	cJSON_Delete(root);
	blog(LOG_INFO, "[VJLink] Loaded metadata for '%s': %u params",
	     entry->id, entry->param_count);
}

static void scan_effects_directory(void)
{
	char *base_path = obs_module_file("effects");
	if (!base_path) {
		blog(LOG_ERROR, "[VJLink] obs_module_file(\"effects\") returned NULL - "
		     "data directory not found!");
		return;
	}
	blog(LOG_INFO, "[VJLink] Scanning effects base path: %s", base_path);

	for (int c = 0; effect_categories[c]; c++) {
		const char *cat = effect_categories[c];

		/* Build path: <module_data>/effects/<category>/ */
		struct dstr dir_path = {0};

		dstr_copy(&dir_path, base_path);
		dstr_cat(&dir_path, "/");
		dstr_cat(&dir_path, cat);

		os_dir_t *dir = os_opendir(dir_path.array);
		if (!dir) {
			blog(LOG_DEBUG, "[VJLink] Category dir not found: %s",
			     dir_path.array);
			dstr_free(&dir_path);
			continue;
		}

		struct os_dirent *dirent;
		while ((dirent = os_readdir(dir)) != NULL) {
			/* Only .effect files */
			const char *ext = strrchr(dirent->d_name, '.');
			if (!ext || strcmp(ext, ".effect") != 0)
				continue;

			/* Extract ID from filename (without extension) */
			char id[64];
			size_t name_len = ext - dirent->d_name;
			if (name_len >= sizeof(id)) name_len = sizeof(id) - 1;
			memcpy(id, dirent->d_name, name_len);
			id[name_len] = '\0';

			/* Build full path */
			struct dstr full_path = {0};
			dstr_copy(&full_path, dir_path.array);
			dstr_cat(&full_path, "/");
			dstr_cat(&full_path, dirent->d_name);

			/* Register and load metadata (name, params, defaults) */
			register_effect(id, id, cat, full_path.array);
			load_effect_metadata(&g_effects[g_effect_count - 1]);

			/* Hide effects that lack a "Draw" technique
			 * (multi-pass sim shaders, utility blits) */
			if (strcmp(id, "particle_sim") == 0 ||
			    strcmp(id, "particle_render") == 0 ||
			    strcmp(id, "videowall_blit") == 0 ||
			    strcmp(id, "luma_alpha") == 0 ||
			    strcmp(id, "vjlink_blend") == 0 ||
			    strcmp(id, "vjlink_master") == 0 ||
			    strcmp(id, "debug_overlay") == 0 ||
			    strcmp(id, "debug_solid") == 0 ||
			    strcmp(id, "vjlink_test") == 0) {
				g_effects[g_effect_count - 1].hidden = true;
			}

			dstr_free(&full_path);
		}

		os_closedir(dir);
		dstr_free(&dir_path);
	}

	bfree(base_path);
}

static void create_fallback_texture(void)
{
	if (g_fallback_tex)
		return;

	/* 1x1 opaque black pixel */
	uint32_t pixel = 0xFF000000;
	const uint8_t *pixel_ptr = (const uint8_t *)&pixel;
	g_fallback_tex = gs_texture_create(1, 1, GS_RGBA, 1,
	                                    &pixel_ptr, 0);
	if (g_fallback_tex)
		blog(LOG_INFO, "[VJLink] Fallback texture created");
}

bool vjlink_effect_system_init(void)
{
	if (g_initialized)
		return true;

	g_effect_count = 0;
	memset(g_effects, 0, sizeof(g_effects));

	scan_effects_directory();

	g_initialized = true;
	blog(LOG_INFO, "[VJLink] Effect system initialized (%u effects registered)",
	     g_effect_count);
	return true;
}

void vjlink_effect_system_shutdown(void)
{
	if (!g_initialized)
		return;

	/*
	 * During obs_shutdown -> free_module, the graphics subsystem may
	 * already be torn down. Attempting to enter graphics or destroy
	 * GPU resources causes access violations. OBS cleans up all GPU
	 * resources automatically, so we just NULL our pointers.
	 */
	for (uint32_t i = 0; i < g_effect_count; i++) {
		g_effects[i].effect = NULL;
		g_effects[i].loaded = false;
		g_effects[i].load_attempted = false;
	}
	g_fallback_tex = NULL;
	/* OBS owns the graphics device during module shutdown. */
	memset(&g_halo_font_image, 0, sizeof(g_halo_font_image));
	g_halo_font_attempted = false;
	memset(&g_halo_damage_image, 0, sizeof(g_halo_damage_image));
	g_halo_damage_attempted = false;
	memset(&g_halo_motion_image, 0, sizeof(g_halo_motion_image));
	g_halo_motion_attempted = false;
	memset(&g_code_font_image, 0, sizeof(g_code_font_image));
	g_code_font_attempted = false;

	g_effect_count = 0;
	g_initialized = false;
	blog(LOG_INFO, "[VJLink] Effect system shutdown");
}

uint32_t vjlink_effect_system_get_count(void)
{
	return g_effect_count;
}

struct vjlink_effect_entry *vjlink_effect_system_get_entry(uint32_t index)
{
	if (index >= g_effect_count)
		return NULL;
	return &g_effects[index];
}

struct vjlink_effect_entry *vjlink_effect_system_find(const char *effect_id)
{
	if (!effect_id)
		return NULL;

	for (uint32_t i = 0; i < g_effect_count; i++) {
		if (strcmp(g_effects[i].id, effect_id) == 0)
			return &g_effects[i];
	}
	return NULL;
}

/*
 * D3D11 skips the entire draw call if any param was never set ("Not all
 * shader parameters were set"). Give every param a type-appropriate
 * default once after compiling and remember the texture params.
 */
static void set_all_param_defaults(struct vjlink_effect_entry *entry)
{
	if (!g_fallback_tex)
		create_fallback_texture();

	entry->tex_param_count = 0;
	size_t num_params = gs_effect_get_num_params(entry->effect);
	for (size_t i = 0; i < num_params; i++) {
		gs_eparam_t *param = gs_effect_get_param_by_idx(entry->effect, i);
		struct gs_effect_param_info info;
		gs_effect_get_param_info(param, &info);

		switch (info.type) {
		case GS_SHADER_PARAM_TEXTURE:
			if (entry->tex_param_count < VJLINK_MAX_TEX_PARAMS)
				entry->tex_params[entry->tex_param_count++] = param;
			if (g_fallback_tex)
				gs_effect_set_texture(param, g_fallback_tex);
			break;
		case GS_SHADER_PARAM_FLOAT:
			gs_effect_set_float(param, 0.0f);
			break;
		case GS_SHADER_PARAM_INT:
			gs_effect_set_int(param, 0);
			break;
		case GS_SHADER_PARAM_BOOL:
			gs_effect_set_bool(param, false);
			break;
		case GS_SHADER_PARAM_VEC2: {
			struct vec2 z;
			vec2_zero(&z);
			gs_effect_set_vec2(param, &z);
			break;
		}
		case GS_SHADER_PARAM_VEC3: {
			struct vec4 z;
			vec4_zero(&z);
			gs_effect_set_val(param, &z, sizeof(float) * 3);
			break;
		}
		case GS_SHADER_PARAM_VEC4: {
			struct vec4 z;
			vec4_zero(&z);
			gs_effect_set_vec4(param, &z);
			break;
		}
		case GS_SHADER_PARAM_MATRIX4X4: {
			/* ViewProj is overwritten by the device at draw time */
			struct matrix4 m;
			matrix4_identity(&m);
			gs_effect_set_matrix4(param, &m);
			break;
		}
		default:
			break;
		}
	}
}

static void cache_standard_params(struct vjlink_effect_entry *entry)
{
	gs_effect_t *e = entry->effect;
	entry->p_view_proj  = gs_effect_get_param_by_name(e, "ViewProj");
	entry->p_audio_tex  = gs_effect_get_param_by_name(e, "audio_tex");
	entry->p_image      = gs_effect_get_param_by_name(e, "image");
	entry->p_input_tex  = gs_effect_get_param_by_name(e, "input_tex");
	entry->p_prev_tex   = gs_effect_get_param_by_name(e, "prev_tex");
	entry->p_resolution = gs_effect_get_param_by_name(e, "resolution");
	entry->p_time       = gs_effect_get_param_by_name(e, "time");
	entry->p_bands      = gs_effect_get_param_by_name(e, "bands");
	entry->p_bands_raw  = gs_effect_get_param_by_name(e, "bands_raw");
	entry->p_chronotensity = gs_effect_get_param_by_name(e, "chronotensity");
	entry->p_beat_phase = gs_effect_get_param_by_name(e, "beat_phase");
	entry->p_bpm        = gs_effect_get_param_by_name(e, "bpm");
	entry->p_beat_confidence = gs_effect_get_param_by_name(e, "beat_confidence");
	entry->p_onset_strength = gs_effect_get_param_by_name(e, "onset_strength");
	entry->p_rms        = gs_effect_get_param_by_name(e, "rms");
	entry->p_kick_onset = gs_effect_get_param_by_name(e, "kick_onset");
	entry->p_snare_onset = gs_effect_get_param_by_name(e, "snare_onset");
	entry->p_hat_onset  = gs_effect_get_param_by_name(e, "hat_onset");
	entry->p_beat_1_4   = gs_effect_get_param_by_name(e, "beat_1_4");
	entry->p_beat_1_8   = gs_effect_get_param_by_name(e, "beat_1_8");
	entry->p_beat_1_16  = gs_effect_get_param_by_name(e, "beat_1_16");
	entry->p_beat_2_1   = gs_effect_get_param_by_name(e, "beat_2_1");
	entry->p_beat_4_1   = gs_effect_get_param_by_name(e, "beat_4_1");
	entry->p_beat_count = gs_effect_get_param_by_name(e, "beat_count");
	entry->p_bands_norm = gs_effect_get_param_by_name(e, "audio_bands_norm");
	entry->p_beat_pulse = gs_effect_get_param_by_name(e, "audio_beat_pulse");
	entry->p_energy = gs_effect_get_param_by_name(e, "audio_energy");
	entry->p_brightness = gs_effect_get_param_by_name(e, "audio_brightness");
	entry->p_energy_trend = gs_effect_get_param_by_name(e, "audio_trend");
	entry->p_drop = gs_effect_get_param_by_name(e, "audio_drop");
	entry->p_palette_id = gs_effect_get_param_by_name(e, "palette_id");
	entry->p_quality    = gs_effect_get_param_by_name(e, "quality");
	entry->p_band_activation = gs_effect_get_param_by_name(e, "band_activation");
	entry->p_macro_energy = gs_effect_get_param_by_name(e, "macro_energy");
	entry->p_macro_chaos = gs_effect_get_param_by_name(e, "macro_chaos");
	entry->p_macro_speed = gs_effect_get_param_by_name(e, "macro_speed");
	entry->p_macro_color = gs_effect_get_param_by_name(e, "macro_color");
	entry->p_strobe_safety = gs_effect_get_param_by_name(e, "strobe_safety");
	entry->p_pad_trigger = gs_effect_get_param_by_name(e, "pad_trigger");
	entry->p_pad_velocity = gs_effect_get_param_by_name(e, "pad_velocity");
	entry->p_pad_index = gs_effect_get_param_by_name(e, "pad_index");
	entry->p_has_input = gs_effect_get_param_by_name(e, "has_input_source");
	entry->p_logo_tex  = gs_effect_get_param_by_name(e, "logo_tex");
	entry->p_logo_tex2 = gs_effect_get_param_by_name(e, "logo_tex2");
	entry->p_logo_tex3 = gs_effect_get_param_by_name(e, "logo_tex3");

	/* Cache custom parameter handles */
	for (uint32_t i = 0; i < entry->param_count; i++) {
		entry->param_handles[i] = gs_effect_get_param_by_name(
			e, entry->params[i].name);
	}
}

bool vjlink_effect_ensure_loaded(struct vjlink_effect_entry *entry)
{
	if (!entry)
		return false;

	if (entry->loaded && entry->effect)
		return true;

	/* A failed compile is not retried every frame; hot-reload clears
	 * compile_failed once the shader file changes. */
	if (entry->compile_failed)
		return false;
	entry->load_attempted = true;

	/* Compile the effect from file */
	blog(LOG_INFO, "[VJLink] Compiling effect '%s' from: %s",
	     entry->id, entry->effect_path);

	char *errors = NULL;
	entry->effect = gs_effect_create_from_file(entry->effect_path, &errors);

	if (!entry->effect) {
		const char *err = errors ? errors : "unknown error";
		blog(LOG_ERROR, "[VJLink] FAILED to compile effect '%s' "
		     "path='%s' error='%s'",
		     entry->id, entry->effect_path, err);

		/* Store error in global context for UI display */
		struct vjlink_context *ctx = vjlink_get_context();
		snprintf(ctx->last_error, sizeof(ctx->last_error),
		         "Effect '%s': %s", entry->id, err);
		ctx->has_error = true;

		/* Append to ring buffer for Web UI Diagnostics panel */
		char err_short[256];
		snprintf(err_short, sizeof(err_short), "%s: %.200s", entry->id, err);
		vjlink_context_log_shader_error(err_short);

		bfree(errors);

		/* Remember the failure and the file time so hot-reload can
		 * retry once the shader is edited. */
		entry->compile_failed = true;
		{
			os_stat_t st;
			if (os_stat(entry->effect_path, &st) == 0)
				entry->file_mtime = st.st_mtime;
		}
		return false;
	}

	if (errors) {
		blog(LOG_WARNING, "[VJLink] Effect '%s' compiled with warnings: %s",
		     entry->id, errors);
		bfree(errors);
	}

	cache_standard_params(entry);
	set_all_param_defaults(entry);
	entry->loaded = true;
	entry->compile_failed = false;

	/* Store file modification time for hot-reload */
	{
		os_stat_t st;
		if (os_stat(entry->effect_path, &st) == 0)
			entry->file_mtime = st.st_mtime;
	}

	blog(LOG_INFO, "[VJLink] Effect '%s' compiled successfully", entry->id);
	return true;
}

static float reaction_source_value(int src);

void vjlink_effect_bind_uniforms(struct vjlink_effect_entry *entry,
                                 gs_texture_t *input_tex,
                                 gs_texture_t *prev_tex,
                                 uint32_t width, uint32_t height)
{
	if (!entry || !entry->effect)
		return;

	struct vjlink_context *ctx = vjlink_get_context();

	/* The user's music routing for this effect: what feeds each audio
	 * input (= each music-driven layer of the shader) */
	refresh_audio_routing(entry);
	float src[VJLINK_REACT_COUNT];
	for (int s = 0; s < VJLINK_REACT_COUNT; s++)
		src[s] = reaction_source_value(s);
	const struct vjlink_input_route *rt = entry->routes;

	/* Ensure fallback texture exists */
	if (!g_fallback_tex)
		create_fallback_texture();

	/* Textures: reset to the fallback every frame, then bind the real
	 * ones below. Numeric params keep their values between draws
	 * (libobs stores them) and got their defaults once at load - see
	 * set_all_param_defaults(). The old code reset every one of up to
	 * ~150 params per effect per frame. */
	for (uint32_t i = 0; i < entry->tex_param_count; i++) {
		if (g_fallback_tex)
			gs_effect_set_texture(entry->tex_params[i], g_fallback_tex);
	}

	/* Now bind actual textures (overriding fallbacks) */

	/* Audio texture */
	if (entry->p_audio_tex) {
		gs_texture_t *audio_tex = vjlink_audio_texture_get();
		if (audio_tex)
			gs_effect_set_texture(entry->p_audio_tex, audio_tex);
	}

	/* Input texture - bind to both "image" and "input_tex" uniforms.
	 * Most filter effects (VHS, RGB Split, etc.) use "image",
	 * while some post-process effects use "input_tex". */
	if (input_tex) {
		if (entry->p_image)
			gs_effect_set_texture(entry->p_image, input_tex);
		if (entry->p_input_tex)
			gs_effect_set_texture(entry->p_input_tex, input_tex);
	}

	/* Previous frame (feedback) */
	if (entry->p_prev_tex && prev_tex)
		gs_effect_set_texture(entry->p_prev_tex, prev_tex);

	/* Resolution */
	if (entry->p_resolution) {
		struct vec2 res;
		vec2_set(&res, (float)width, (float)height);
		gs_effect_set_vec2(entry->p_resolution, &res);
	}

	/* Time. Shaders that read macro_speed scale their own motion; all
	 * others get the SPEED-macro scaled clock so the macro works
	 * everywhere. */
	if (entry->p_time)
		gs_effect_set_float(entry->p_time, entry->p_macro_speed
			? ctx->elapsed_time : ctx->fx_time);

	/* Bands */
	if (entry->p_bands) {
		struct vec4 bands;
		vec4_set(&bands,
			vjlink_route_value(&rt[VJLINK_IN_BASS], ctx->bands[0], src),
			vjlink_route_value(&rt[VJLINK_IN_LOWMID], ctx->bands[1], src),
			vjlink_route_value(&rt[VJLINK_IN_HIGHMID], ctx->bands[2], src),
			vjlink_route_value(&rt[VJLINK_IN_TREBLE], ctx->bands[3], src));
		gs_effect_set_vec4(entry->p_bands, &bands);
	}
	if (entry->p_bands_raw) {
		struct vec4 bands_raw;
		vec4_set(&bands_raw,
			vjlink_route_value(&rt[VJLINK_IN_BASS], ctx->bands_raw[0], src),
			vjlink_route_value(&rt[VJLINK_IN_LOWMID], ctx->bands_raw[1], src),
			vjlink_route_value(&rt[VJLINK_IN_HIGHMID], ctx->bands_raw[2], src),
			vjlink_route_value(&rt[VJLINK_IN_TREBLE], ctx->bands_raw[3], src));
		gs_effect_set_vec4(entry->p_bands_raw, &bands_raw);
	}
	if (entry->p_chronotensity) {
		struct vec4 chrono;
		vec4_set(&chrono,
			ctx->chronotensity[0], ctx->chronotensity[1],
			ctx->chronotensity[2], ctx->chronotensity[3]);
		gs_effect_set_vec4(entry->p_chronotensity, &chrono);
	}

	/* Beat phase */
	const struct vjlink_input_route *beat_rt = &rt[VJLINK_IN_BEAT];
	if (entry->p_beat_phase)
		gs_effect_set_float(entry->p_beat_phase,
			vjlink_route_beat_phase(beat_rt, ctx->beat_phase, src));

	/* BPM */
	if (entry->p_bpm)
		gs_effect_set_float(entry->p_bpm, ctx->bpm);
	if (entry->p_beat_confidence)
		gs_effect_set_float(entry->p_beat_confidence, ctx->beat_confidence);
	if (entry->p_onset_strength)
		gs_effect_set_float(entry->p_onset_strength,
			vjlink_route_value(&rt[VJLINK_IN_ONSET], ctx->onset_strength, src));
	if (entry->p_rms)
		gs_effect_set_float(entry->p_rms,
			vjlink_route_value(&rt[VJLINK_IN_LEVEL], ctx->rms, src));
	if (entry->p_kick_onset)
		gs_effect_set_float(entry->p_kick_onset,
			vjlink_route_value(&rt[VJLINK_IN_KICK], ctx->kick_onset, src));
	if (entry->p_snare_onset)
		gs_effect_set_float(entry->p_snare_onset,
			vjlink_route_value(&rt[VJLINK_IN_SNARE], ctx->snare_onset, src));
	if (entry->p_hat_onset)
		gs_effect_set_float(entry->p_hat_onset,
			vjlink_route_value(&rt[VJLINK_IN_HAT], ctx->hat_onset, src));
	if (entry->p_beat_1_4)
		gs_effect_set_float(entry->p_beat_1_4,
			vjlink_route_beat_phase(beat_rt, ctx->beat_1_4, src));
	if (entry->p_beat_1_8)
		gs_effect_set_float(entry->p_beat_1_8,
			vjlink_route_beat_phase(beat_rt, ctx->beat_1_8, src));
	if (entry->p_beat_1_16)
		gs_effect_set_float(entry->p_beat_1_16,
			vjlink_route_beat_phase(beat_rt, ctx->beat_1_16, src));
	if (entry->p_beat_2_1)
		gs_effect_set_float(entry->p_beat_2_1, ctx->beat_2_1);
	if (entry->p_beat_4_1)
		gs_effect_set_float(entry->p_beat_4_1, ctx->beat_4_1);
	if (entry->p_beat_count)
		gs_effect_set_float(entry->p_beat_count, (float)(ctx->beat_count & 0xFFFF));
	if (entry->p_bands_norm) {
		struct vec4 bn;
		vec4_set(&bn,
			vjlink_route_value(&rt[VJLINK_IN_BASS], ctx->bands_norm[0], src),
			vjlink_route_value(&rt[VJLINK_IN_LOWMID], ctx->bands_norm[1], src),
			vjlink_route_value(&rt[VJLINK_IN_HIGHMID], ctx->bands_norm[2], src),
			vjlink_route_value(&rt[VJLINK_IN_TREBLE], ctx->bands_norm[3], src));
		gs_effect_set_vec4(entry->p_bands_norm, &bn);
	}
	if (entry->p_beat_pulse)
		gs_effect_set_float(entry->p_beat_pulse,
			vjlink_route_value(beat_rt, ctx->beat_pulse, src));
	if (entry->p_energy)
		gs_effect_set_float(entry->p_energy, ctx->energy);
	if (entry->p_brightness)
		gs_effect_set_float(entry->p_brightness, ctx->brightness);
	if (entry->p_energy_trend)
		gs_effect_set_float(entry->p_energy_trend, ctx->energy_trend);
	if (entry->p_drop)
		gs_effect_set_float(entry->p_drop, ctx->drop);
	if (entry->p_palette_id)
		gs_effect_set_float(entry->p_palette_id, (float)ctx->palette_id);

	/* GPU quality level (0=low, 1=medium, 2=high) */
	if (entry->p_quality)
		gs_effect_set_float(entry->p_quality, (float)ctx->gpu_quality);

	if (entry->p_macro_energy)
		gs_effect_set_float(entry->p_macro_energy, ctx->macro_energy);
	if (entry->p_macro_chaos)
		gs_effect_set_float(entry->p_macro_chaos, ctx->macro_chaos);
	if (entry->p_macro_speed)
		gs_effect_set_float(entry->p_macro_speed, ctx->macro_speed);
	if (entry->p_macro_color)
		gs_effect_set_float(entry->p_macro_color, ctx->macro_color);
	if (entry->p_strobe_safety)
		gs_effect_set_float(entry->p_strobe_safety, ctx->strobe_safety_max);
	if (entry->p_pad_trigger)
		gs_effect_set_float(entry->p_pad_trigger, ctx->pad_trigger);
	if (entry->p_pad_velocity)
		gs_effect_set_float(entry->p_pad_velocity, ctx->pad_velocity);
	if (entry->p_pad_index)
		gs_effect_set_float(entry->p_pad_index, (float)ctx->pad_index);

	/* Logo textures (up to 3 user-selected images). Keep explicit
	 * fallbacks here so logo-driven shaders never draw with unset slots. */
	if (entry->p_logo_tex)
		gs_effect_set_texture(entry->p_logo_tex,
			ctx->logo_texture ? ctx->logo_texture : g_fallback_tex);
	if (entry->p_logo_tex2)
		gs_effect_set_texture(entry->p_logo_tex2,
			ctx->logo_texture2 ? ctx->logo_texture2 : g_fallback_tex);
	if (entry->p_logo_tex3)
		gs_effect_set_texture(entry->p_logo_tex3,
			ctx->logo_texture3 ? ctx->logo_texture3 : g_fallback_tex);
	{
		gs_eparam_t *code_font = gs_effect_get_param_by_name(entry->effect,
			"code_font_tex");
		if (code_font) {
			gs_texture_t *texture = code_font_texture();
			gs_effect_set_texture(code_font,
			                      texture ? texture : g_fallback_tex);
		}
	}
	if (strcmp(entry->id, "screen_ring") == 0) {
		gs_eparam_t *font = gs_effect_get_param_by_name(entry->effect,
			"halo_font_tex");
		gs_eparam_t *damage = gs_effect_get_param_by_name(entry->effect,
			"halo_damage_tex");
		gs_eparam_t *motion = gs_effect_get_param_by_name(entry->effect,
			"halo_motion_tex");
		if (font) {
			gs_texture_t *texture = halo_font_texture();
			gs_effect_set_texture(font, texture ? texture : g_fallback_tex);
		}
		if (damage) {
			gs_texture_t *texture = halo_damage_texture();
			gs_effect_set_texture(damage, texture ? texture : g_fallback_tex);
		}
		if (motion) {
			gs_texture_t *texture = halo_motion_texture();
			gs_effect_set_texture(motion, texture ? texture : g_fallback_tex);
		}
	}
}

static float reaction_source_value(int src)
{
	struct vjlink_context *ctx = vjlink_get_context();
	switch (src) {
	case VJLINK_REACT_KICK:       return ctx->kick_onset;
	case VJLINK_REACT_SNARE:      return ctx->snare_onset;
	case VJLINK_REACT_HAT:        return ctx->hat_onset;
	case VJLINK_REACT_BEAT:       return ctx->beat_pulse;
	case VJLINK_REACT_DROP:       return ctx->drop;
	case VJLINK_REACT_ENERGY:     return ctx->energy;
	case VJLINK_REACT_BRIGHTNESS: return ctx->brightness;
	case VJLINK_REACT_BUILD:      return ctx->energy_trend > 0.0f ? ctx->energy_trend : 0.0f;
	case VJLINK_REACT_BASS:       return ctx->bands_norm[0];
	case VJLINK_REACT_MID:        return (ctx->bands_norm[1] + ctx->bands_norm[2]) * 0.5f;
	case VJLINK_REACT_TREBLE:     return ctx->bands_norm[3];
	case VJLINK_REACT_ONSET:      return ctx->onset_strength;
	case VJLINK_REACT_LOWMID:     return ctx->bands_norm[1];
	case VJLINK_REACT_HIGHMID:    return ctx->bands_norm[2];
	case VJLINK_REACT_LEVEL:      return ctx->rms;
	default:                      return 0.0f;
	}
}

/* Evaluates the entry's reactions for the current audio frame. Returns
 * how many params got a reacted value (out arrays). The current value
 * stays the base, so sliders, presets and mappings keep working. */
static uint32_t compute_reactions(struct vjlink_effect_entry *entry,
                                  const float values[][4],
                                  float *out, int *out_param)
{
	if (!entry->reaction_count)
		return 0;
	struct vjlink_context *ctx = vjlink_get_context();

	/* REACT macro: 0 = off, 0.5 = as designed, 1 = double */
	float global = ctx->macro_react * 2.0f;
	if (global <= 0.001f)
		return 0;

	/* The effect's own "Audio Drive" scales its reactions too
	 * (relative to its default, so the default means "as designed") */
	float drive = 1.0f;
	if (entry->drive_index >= 0) {
		const struct vjlink_param_def *d = &entry->params[entry->drive_index];
		float cur = values ? values[entry->drive_index][0] : d->default_val[0];
		float def = d->default_val[0] > 0.0f ? d->default_val[0] : 1.0f;
		drive = cur / def;
		if (drive < 0.0f) drive = 0.0f;
	}
	if (drive <= 0.001f)
		return 0;

	uint64_t now = os_gettime_ns();
	float dt = entry->reaction_last_ns
		? (float)((double)(now - entry->reaction_last_ns) * 1e-9) : 0.0f;
	if (dt < 0.0f || dt > 0.25f)
		dt = 0.0f;
	entry->reaction_last_ns = now;

	uint32_t n = 0;
	for (uint32_t i = 0; i < entry->reaction_count; i++) {
		struct vjlink_reaction *r = &entry->reactions[i];
		const struct vjlink_param_def *def = &entry->params[r->param_index];
		float v = reaction_source_value(r->source);
		if (v < 0.0f) v = 0.0f;
		if (v > 1.0f) v = 1.0f;
		switch (r->curve) {
		case 1: v = v * v; break;
		case 2: v = sqrtf(v); break;
		case 3: v = v > 0.5f ? 1.0f : 0.0f; break;
		case 4: v = v * v * v; break;
		default: break;
		}
		if (r->smoothing > 0.0f && dt > 0.0f) {
			float keep = powf(r->smoothing > 0.95f ? 0.95f : r->smoothing,
			                  dt / 0.05f);
			r->state = v + (r->state - v) * keep;
			v = r->state;
		} else {
			r->state = v;
		}

		/* Several reactions may target the same param: they add up */
		float base = values ? values[r->param_index][0]
		                    : def->default_val[0];
		int slot = -1;
		for (uint32_t k = 0; k < n; k++)
			if (out_param[k] == r->param_index)
				slot = (int)k;
		if (slot < 0) {
			slot = (int)n++;
			out_param[slot] = r->param_index;
			out[slot] = base;
		}
		out[slot] += v * (def->max_val - def->min_val) * r->amount *
		             drive * global;
		if (def->max_val > def->min_val) {
			if (out[slot] < def->min_val) out[slot] = def->min_val;
			if (out[slot] > def->max_val) out[slot] = def->max_val;
		}
	}
	return n;
}

void vjlink_effect_bind_custom_params(struct vjlink_effect_entry *entry,
                                       const float values[][4])
{
	if (!entry)
		return;

	/* The effect's own audio reactions on top of the current values
	 * (or the user's replacement list) */
	refresh_audio_routing(entry);
	float reacted[VJLINK_MAX_REACTIONS];
	int reacted_param[VJLINK_MAX_REACTIONS];
	uint32_t nreact = compute_reactions(entry, values, reacted, reacted_param);

	for (uint32_t p = 0; p < entry->param_count; p++) {
		gs_eparam_t *handle = entry->param_handles[p];
		if (!handle)
			continue;

		const float *v = values ? values[p] : entry->params[p].default_val;
		float rv[4];
		for (uint32_t k = 0; k < nreact; k++) {
			if (reacted_param[k] == (int)p) {
				memcpy(rv, v, sizeof(rv));
				rv[0] = reacted[k];
				v = rv;
			}
		}

		switch (entry->params[p].type) {
		case VJLINK_PARAM_FLOAT:
		case VJLINK_PARAM_INT:
		case VJLINK_PARAM_BOOL:
			gs_effect_set_float(handle, v[0]);
			break;
		case VJLINK_PARAM_VEC2: {
			struct vec2 vec;
			vec2_set(&vec, v[0], v[1]);
			gs_effect_set_vec2(handle, &vec);
			break;
		}
		case VJLINK_PARAM_COLOR:
		case VJLINK_PARAM_VEC4: {
			struct vec4 vec;
			vec4_set(&vec, v[0], v[1], v[2], v[3]);
			gs_effect_set_vec4(handle, &vec);
			break;
		}
		}
	}
}

void vjlink_effect_set_param_float(struct vjlink_effect_entry *entry,
                                   const char *name, float value)
{
	if (!entry || !entry->effect || !name)
		return;

	gs_eparam_t *param = gs_effect_get_param_by_name(entry->effect, name);
	if (param)
		gs_effect_set_float(param, value);
}

void vjlink_effect_set_param_vec4(struct vjlink_effect_entry *entry,
                                  const char *name, const struct vec4 *value)
{
	if (!entry || !entry->effect || !name || !value)
		return;

	gs_eparam_t *param = gs_effect_get_param_by_name(entry->effect, name);
	if (param)
		gs_effect_set_vec4(param, value);
}

bool vjlink_effect_check_hot_reload(struct vjlink_effect_entry *entry)
{
	if (!entry || !entry->effect_path[0] ||
	    (!entry->loaded && !entry->compile_failed))
		return false;

	os_stat_t st;
	if (os_stat(entry->effect_path, &st) != 0)
		return false;

	if (st.st_mtime <= entry->file_mtime)
		return false;

	/* File has been modified — recompile */
	blog(LOG_INFO, "[VJLink] Hot-reload: '%s' modified, recompiling...",
	     entry->id);

	if (entry->effect) {
		gs_effect_destroy(entry->effect);
		entry->effect = NULL;
	}
	entry->loaded = false;
	entry->compile_failed = false;

	/* Clear cached param handles */
	entry->p_view_proj = NULL;
	entry->p_audio_tex = NULL;
	entry->p_image = NULL;
	entry->p_input_tex = NULL;
	entry->p_prev_tex = NULL;
	entry->p_resolution = NULL;
	entry->p_time = NULL;
	entry->p_bands = NULL;
	entry->p_bands_raw = NULL;
	entry->p_chronotensity = NULL;
	entry->p_beat_phase = NULL;
	entry->p_bpm = NULL;
	entry->p_beat_confidence = NULL;
	entry->p_onset_strength = NULL;
	entry->p_rms = NULL;
	entry->p_kick_onset = NULL;
	entry->p_snare_onset = NULL;
	entry->p_hat_onset = NULL;
	entry->p_beat_1_4 = NULL;
	entry->p_beat_1_8 = NULL;
	entry->p_beat_1_16 = NULL;
	entry->p_beat_2_1 = NULL;
	entry->p_beat_4_1 = NULL;
	entry->p_beat_count = NULL;
	entry->p_bands_norm = NULL;
	entry->p_beat_pulse = NULL;
	entry->p_energy = NULL;
	entry->p_brightness = NULL;
	entry->p_energy_trend = NULL;
	entry->p_drop = NULL;
	entry->p_palette_id = NULL;
	entry->p_quality = NULL;
	entry->p_band_activation = NULL;
	entry->p_macro_energy = NULL;
	entry->p_macro_chaos = NULL;
	entry->p_macro_speed = NULL;
	entry->p_macro_color = NULL;
	entry->p_strobe_safety = NULL;
	entry->p_pad_trigger = NULL;
	entry->p_pad_velocity = NULL;
	entry->p_pad_index = NULL;
	entry->p_has_input = NULL;
	entry->p_logo_tex = NULL;
	entry->p_logo_tex2 = NULL;
	entry->p_logo_tex3 = NULL;
	memset(entry->param_handles, 0, sizeof(entry->param_handles));

	load_effect_metadata(entry);

	/* Reload */
	bool ok = vjlink_effect_ensure_loaded(entry);
	if (ok)
		blog(LOG_INFO, "[VJLink] Hot-reload: '%s' recompiled OK", entry->id);
	else
		blog(LOG_ERROR, "[VJLink] Hot-reload: '%s' FAILED", entry->id);

	return ok;
}
