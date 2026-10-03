#include "compositor.h"
#include "effect_system.h"
#include "band_effects.h"
#include "rendering/engine3d.h"
#include "rendering/strobe_limiter.h"
#include "audio/audio_texture.h"
#include <obs-module.h>
#include <graphics/matrix4.h>
#include <util/platform.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>

#define VJLINK_DEG_TO_RAD 0.01745329251994329577f

static void create_feedback_buffers(struct vjlink_compositor *comp)
{
	if (comp->feedback_a)
		gs_texrender_destroy(comp->feedback_a);
	if (comp->feedback_b)
		gs_texrender_destroy(comp->feedback_b);

	comp->feedback_a = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	comp->feedback_b = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	comp->feedback_current = false;
}

static void create_chain_render_targets(struct vjlink_compositor *comp)
{
	for (uint32_t i = 0; i < VJLINK_MAX_CHAIN; i++) {
		if (comp->chain[i].output)
			gs_texrender_destroy(comp->chain[i].output);
		comp->chain[i].output = gs_texrender_create(GS_RGBA, GS_Z24_S8);
	}
}

static gs_texture_t *create_opaque_black_tex(uint32_t width, uint32_t height)
{
	size_t pixels = (size_t)width * height;
	uint32_t *data = calloc(pixels, sizeof(uint32_t));
	if (!data)
		return NULL;

	for (size_t i = 0; i < pixels; i++)
		data[i] = 0xFF000000;

	const uint8_t *ptr = (const uint8_t *)data;
	gs_texture_t *tex = gs_texture_create(width, height, GS_RGBA, 1, &ptr, 0);
	free(data);
	return tex;
}

static void bind_internal_effect_defaults(gs_effect_t *effect,
                                          gs_texture_t *fallback_tex)
{
	if (!effect)
		return;

	size_t num_params = gs_effect_get_num_params(effect);
	for (size_t i = 0; i < num_params; i++) {
		gs_eparam_t *param = gs_effect_get_param_by_idx(effect, i);
		struct gs_effect_param_info info;

		gs_effect_get_param_info(param, &info);
		switch (info.type) {
		case GS_SHADER_PARAM_TEXTURE:
			if (fallback_tex)
				gs_effect_set_texture(param, fallback_tex);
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
			struct matrix4 m;
			if (info.name && strcmp(info.name, "ViewProj") == 0)
				gs_matrix_get(&m);
			else
				matrix4_identity(&m);
			gs_effect_set_matrix4(param, &m);
			break;
		}
		default:
			break;
		}
	}
}

struct vjlink_compositor *vjlink_compositor_create_renderer(uint32_t width,
                                                            uint32_t height)
{
	struct vjlink_compositor *comp = calloc(1, sizeof(*comp));
	if (!comp)
		return NULL;

	comp->width = width;
	comp->height = height;
	comp->chain_length = 0;

	/* Initialize effect system if needed */
	vjlink_effect_system_init();

	/* Create GPU resources (must be in graphics context) */
	create_feedback_buffers(comp);
	create_chain_render_targets(comp);

	/* Seed texture: opaque black at full resolution.
	 * Used as input_tex for filter effects before feedback has content. */
	comp->seed_tex = create_opaque_black_tex(width, height);

	/* Initialize per-band effect system */
	vjlink_band_effects_init(&comp->band_fx, width, height);
	comp->engine3d = vjlink_engine3d_create();

	comp->initialized = true;
	blog(LOG_INFO, "[VJLink] Compositor renderer created (%ux%u)", width, height);
	return comp;
}

void vjlink_compositor_destroy_renderer(struct vjlink_compositor *comp)
{
	if (!comp)
		return;

	for (uint32_t i = 0; i < VJLINK_MAX_CHAIN; i++) {
		if (comp->chain[i].output) {
			gs_texrender_destroy(comp->chain[i].output);
			comp->chain[i].output = NULL;
		}
	}

	if (comp->feedback_a) {
		gs_texrender_destroy(comp->feedback_a);
		comp->feedback_a = NULL;
	}
	if (comp->feedback_b) {
		gs_texrender_destroy(comp->feedback_b);
		comp->feedback_b = NULL;
	}
	if (comp->blend_effect) {
		gs_effect_destroy(comp->blend_effect);
		comp->blend_effect = NULL;
	}
	if (comp->master_effect) {
		gs_effect_destroy(comp->master_effect);
		comp->master_effect = NULL;
	}
	if (comp->master_target) {
		gs_texrender_destroy(comp->master_target);
		comp->master_target = NULL;
	}
	for (int i = 0; i < 2; i++) {
		if (comp->blend_targets[i]) {
			gs_texrender_destroy(comp->blend_targets[i]);
			comp->blend_targets[i] = NULL;
		}
	}
	if (comp->seed_tex) {
		gs_texture_destroy(comp->seed_tex);
		comp->seed_tex = NULL;
	}
	if (comp->luma_alpha_effect) {
		gs_effect_destroy(comp->luma_alpha_effect);
		comp->luma_alpha_effect = NULL;
	}
	if (comp->luma_alpha_target) {
		gs_texrender_destroy(comp->luma_alpha_target);
		comp->luma_alpha_target = NULL;
	}
	if (comp->debug_effect) {
		gs_effect_destroy(comp->debug_effect);
		comp->debug_effect = NULL;
	}
	if (comp->debug_target) {
		gs_texrender_destroy(comp->debug_target);
		comp->debug_target = NULL;
	}
	if (comp->engine3d) {
		vjlink_engine3d_destroy(comp->engine3d);
		comp->engine3d = NULL;
	}

	vjlink_band_effects_destroy(&comp->band_fx);

	free(comp);
	blog(LOG_INFO, "[VJLink] Compositor renderer destroyed");
}

void vjlink_compositor_resize(struct vjlink_compositor *comp,
                              uint32_t width, uint32_t height)
{
	if (!comp || (comp->width == width && comp->height == height))
		return;

	comp->width = width;
	comp->height = height;

	/* Recreate render targets at new size */
	create_feedback_buffers(comp);
	create_chain_render_targets(comp);

	/* Recreate seed texture at new size */
	if (comp->seed_tex) {
		gs_texture_destroy(comp->seed_tex);
		comp->seed_tex = NULL;
	}
	comp->seed_tex = create_opaque_black_tex(width, height);

	vjlink_band_effects_resize(&comp->band_fx, width, height);

	blog(LOG_INFO, "[VJLink] Compositor resized to %ux%u", width, height);
}

void vjlink_compositor_set_effect(struct vjlink_compositor *comp,
                                  const char *effect_id)
{
	if (!comp)
		return;

	vjlink_compositor_chain_clear(comp);
	vjlink_compositor_chain_add(comp, effect_id, VJLINK_BLEND_NORMAL, 1.0f);
}

bool vjlink_compositor_chain_add(struct vjlink_compositor *comp,
                                 const char *effect_id,
                                 enum vjlink_blend_mode blend_mode,
                                 float blend_alpha)
{
	if (!comp || comp->chain_length >= VJLINK_MAX_CHAIN)
		return false;

	struct vjlink_effect_entry *entry = vjlink_effect_system_find(effect_id);
	if (!entry) {
		blog(LOG_WARNING, "[VJLink] Effect '%s' not found in registry", effect_id);
		return false;
	}

	struct vjlink_effect_node *node = &comp->chain[comp->chain_length];
	strncpy(node->effect_id, effect_id, sizeof(node->effect_id) - 1);
	node->entry = entry;
	node->enabled = true;
	node->activated_at_ns = os_gettime_ns();
	node->halo_ring_last_ns = 0;
	node->halo_ring_phase = 0.0f;
	node->blend_alpha = blend_alpha;
	node->blend_mode = blend_mode;

	/* Set default parameter values */
	for (uint32_t i = 0; i < entry->param_count; i++) {
		memcpy(node->requested_param_values[i], entry->params[i].default_val,
		       sizeof(float) * 4);
		memcpy(node->param_values[i], node->requested_param_values[i],
		       sizeof(float) * 4);
		node->param_values[i][0] = vjlink_strobe_limit_rate(
			entry->params[i].name, node->requested_param_values[i][0]);
	}

	comp->chain_length++;
	blog(LOG_INFO, "[VJLink] Added effect '%s' to chain (index %u)",
	     effect_id, comp->chain_length - 1);
	return true;
}

void vjlink_compositor_chain_clear(struct vjlink_compositor *comp)
{
	if (!comp)
		return;

	for (uint32_t i = 0; i < comp->chain_length; i++) {
		comp->chain[i].entry = NULL;
		comp->chain[i].enabled = false;
		memset(comp->chain[i].effect_id, 0, sizeof(comp->chain[i].effect_id));
	}
	comp->chain_length = 0;
}

void vjlink_compositor_set_chain_param(struct vjlink_compositor *comp,
                                       uint32_t chain_index,
                                       const char *param_name,
                                       float value)
{
	if (!comp || !param_name)
		return;

	if (chain_index >= comp->chain_length) {
		blog(LOG_DEBUG, "[VJLink] SetParam '%s'=%.3f DROPPED: "
		     "chain_index=%u >= chain_length=%u",
		     param_name, value, chain_index, comp->chain_length);
		return;
	}

	struct vjlink_effect_node *node = &comp->chain[chain_index];
	if (!node->entry) {
		blog(LOG_DEBUG, "[VJLink] SetParam '%s' DROPPED: no entry",
		     param_name);
		return;
	}
	/* This command is consumed on the render thread after earlier queued
	 * text edits. It synchronizes the effect-local animation clock without
	 * rebuilding the node and losing those edits. */
	if (strcmp(param_name, "halo_clock_reset") == 0 &&
	    strcmp(node->entry->id, "screen_ring") == 0) {
		node->activated_at_ns = os_gettime_ns();
		node->halo_ring_last_ns = 0;
		node->halo_ring_phase = 0.0f;
		return;
	}

	for (uint32_t i = 0; i < node->entry->param_count; i++) {
		if (strcmp(node->entry->params[i].name, param_name) == 0) {
			node->requested_param_values[i][0] = value;
			node->param_values[i][0] = vjlink_strobe_limit_rate(param_name, value);
			blog(LOG_DEBUG, "[VJLink] SetParam '%s'=%.3f OK (idx=%u)",
			     param_name, value, i);
			return;
		}
	}

	blog(LOG_DEBUG, "[VJLink] SetParam '%s'=%.3f NO MATCH in '%s' "
	     "(param_count=%u)",
	     param_name, value, node->entry->id, node->entry->param_count);
}

void vjlink_compositor_apply_strobe_rate_limit(struct vjlink_compositor *comp)
{
	if (!comp)
		return;
	for (uint32_t chain_index = 0; chain_index < comp->chain_length;
	     chain_index++) {
		struct vjlink_effect_node *node = &comp->chain[chain_index];
		if (!node->entry)
			continue;
		for (uint32_t i = 0; i < node->entry->param_count; i++) {
			vjlink_strobe_reapply_requested(
				vjlink_get_context()->strobe_rate_limit_hz,
				node->entry->params[i].name,
				node->requested_param_values[i][0],
				&node->param_values[i][0]);
		}
	}
}

static float clampf_local(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static float node_param_value(const struct vjlink_effect_node *node,
                              const char *param_name, float fallback)
{
	if (!node || !node->entry || !param_name)
		return fallback;

	for (uint32_t i = 0; i < node->entry->param_count; i++) {
		if (strcmp(node->entry->params[i].name, param_name) == 0)
			return node->param_values[i][0];
	}

	return fallback;
}

static bool node_uses_true3d_mesh(const struct vjlink_effect_node *node)
{
	if (!node || !node->entry)
		return false;

	return strcmp(node->entry->id, "logo_extrude_3d") == 0 ||
	       strcmp(node->entry->id, "screen_ring") == 0;
}

static void set_effect_float_by_name(struct vjlink_effect_entry *entry,
                                     const char *name, float value)
{
	if (!entry || !entry->effect || !name)
		return;

	gs_eparam_t *param = gs_effect_get_param_by_name(entry->effect, name);
	if (param)
		gs_effect_set_float(param, value);
}

/* Mirrors haloLayerAudio() in screen_ring.effect so mesh geometry and the
 * shader layers react to the same source selection. */
static float halo_layer_audio(const struct vjlink_effect_node *node,
                              const struct vjlink_context *ctx,
                              const char *src_param, float src_default,
                              const char *amt_param, float amt_default)
{
	int src = (int)floorf(node_param_value(node, src_param, src_default) + 0.5f);
	float v = 0.0f;
	if (src >= 1 && src <= 4)
		v = fmaxf(ctx->bands[src - 1], ctx->bands_raw[src - 1]);
	else if (src == 5)
		v = ctx->rms * 2.0f;
	else if (src == 6)
		v = powf(clampf_local(1.0f - ctx->beat_phase, 0.0f, 1.0f), 3.0f);
	else if (src == 7)
		v = ctx->kick_onset;
	else if (src == 8)
		v = ctx->snare_onset;
	else if (src == 9)
		v = ctx->onset_strength;
	float amt = amt_param ? node_param_value(node, amt_param, amt_default)
	                      : amt_default;
	return clampf_local(v, 0.0f, 1.0f) * fmaxf(amt, 0.0f) *
	       fmaxf(node_param_value(node, "layer_audio_master", 1.0f), 0.0f);
}

static float halo_reference_exposure(float local_time)
{
	/* Typography exposure follows the visible words in the reference. A
	 * center-pixel luminance curve undercounted frames where smoke covered
	 * the middle while bright words remained visible elsewhere. */
	static const float levels[16] = {
		0.35f, 0.30f, 0.50f, 0.78f,
		0.94f, 1.00f, 0.90f, 0.82f,
		0.93f, 0.91f, 0.98f, 0.88f,
		0.82f, 0.84f, 1.05f, 1.25f,
	};
	float phase = fmodf(fmaxf(local_time, 0.0f), 4.79f) *
	              (16.0f / 4.79f);
	int first = (int)floorf(phase);
	if (first > 15) first = 15;
	int second = (first + 1) % 16;
	float blend = phase - (float)first;
	return levels[first] + (levels[second] - levels[first]) * blend;
}

static float halo_reference_roll(float local_time)
{
	/* Frame study of HALO SCREEN.gif: the text axis changes sign several
	 * times during a loop. This is an offset to the user's static tilt. */
	static const float seconds[] = {
		0.000f, 0.455f, 0.970f, 1.566f, 1.870f, 2.314f,
		2.759f, 3.365f, 4.113f, 4.406f, 4.790f,
	};
	static const float degrees[] = {
		8.0f, 10.0f, 10.0f, -16.0f, -5.0f, 13.0f,
		9.0f, 6.0f, -10.0f, -5.0f, 8.0f,
	};
	float phase = fmodf(fmaxf(local_time, 0.0f), 4.79f);
	for (size_t i = 1; i < sizeof(seconds) / sizeof(seconds[0]); ++i) {
		if (phase > seconds[i]) continue;
		float blend = (phase - seconds[i - 1]) /
		              (seconds[i] - seconds[i - 1]);
		blend = blend * blend * (3.0f - 2.0f * blend);
		return degrees[i - 1] +
		       (degrees[i] - degrees[i - 1]) * blend;
	}
	return degrees[0];
}

static float halo_reference_pitch(float local_time)
{
	/* Full 158-frame table of HALO SCREEN.gif (frame-table-page1..4):
	 * negative = viewed from above (large near words low), positive =
	 * viewed from below (large words high). Frames 24-48 and 112-135 are
	 * from below; 63-89 and the loop end are the most open from above. */
	static const float seconds[] = {
		0.000f, 0.650f, 0.800f, 1.400f, 1.550f, 1.850f, 2.050f,
		2.650f, 2.850f, 3.300f, 3.450f, 3.700f, 4.050f, 4.250f,
		4.600f, 4.790f,
	};
	static const float degrees[] = {
		-6.0f, -6.0f, 8.0f, 8.0f, -4.0f, -4.0f, -12.0f,
		-12.0f, -6.0f, -6.0f, 6.0f, 8.0f, 8.0f, -6.0f,
		-12.0f, -6.0f,
	};
	float phase = fmodf(fmaxf(local_time, 0.0f), 4.79f);
	for (size_t i = 1; i < sizeof(seconds) / sizeof(seconds[0]); ++i) {
		if (phase > seconds[i]) continue;
		float blend = (phase - seconds[i - 1]) /
		              (seconds[i] - seconds[i - 1]);
		blend = blend * blend * (3.0f - 2.0f * blend);
		return degrees[i - 1] +
		       (degrees[i] - degrees[i - 1]) * blend;
	}
	return degrees[0];
}

static float halo_random_signed(uint32_t seed)
{
	seed ^= seed >> 16;
	seed *= 0x7feb352dU;
	seed ^= seed >> 15;
	seed *= 0x846ca68bU;
	seed ^= seed >> 16;
	return ((float)(seed & 0x00ffffffU) / 8388607.5f) - 1.0f;
}

static void halo_rotate_plane_position(float *x, float *y,
                                       float cosine, float sine)
{
	float original_x = *x;
	*x = original_x * cosine - *y * sine;
	*y = original_x * sine + *y * cosine;
}

static void bind_chain_audio_activation(struct vjlink_effect_entry *entry)
{
	if (!entry || !entry->p_band_activation)
		return;

	struct vjlink_context *ctx = vjlink_get_context();
	float max_band = ctx->bands[0];
	for (int b = 1; b < 4; b++) {
		if (ctx->bands[b] > max_band)
			max_band = ctx->bands[b];
	}
	gs_effect_set_float(entry->p_band_activation, max_band);
}

static void bind_mesh_controls(struct vjlink_effect_entry *entry,
                               float kind, float lane, float alpha)
{
	set_effect_float_by_name(entry, "mesh_kind", kind);
	set_effect_float_by_name(entry, "mesh_text_lane", lane);
	set_effect_float_by_name(entry, "mesh_alpha", alpha);
}

static void draw_fullscreen_effect_draw(struct vjlink_effect_entry *entry,
                                        uint32_t width, uint32_t height)
{
	if (!entry || !entry->effect)
		return;

	gs_ortho(0.0f, (float)width, 0.0f, (float)height, -100.0f, 100.0f);
	gs_matrix_identity();
	bind_mesh_controls(entry, 0.0f, 0.0f, 1.0f);

	while (gs_effect_loop(entry->effect, "Draw")) {
		gs_draw_sprite(NULL, 0, width, height);
	}
}

static void draw_mesh_object(struct vjlink_effect_node *node,
                             struct vjlink_mesh *mesh,
                             gs_texture_t *input_tex,
                             gs_texture_t *prev_tex,
                             uint32_t width, uint32_t height,
                             bool has_real_input,
                             float kind, float lane, float alpha,
                             float text_scroll,
                             float x, float y, float z,
                             float sx, float sy, float sz,
                             float rx, float ry, float rz)
{
	struct vjlink_effect_entry *entry = node ? node->entry : NULL;
	if (!entry || !entry->effect || !mesh)
		return;

	gs_matrix_push();
	gs_matrix_identity();
	gs_matrix_translate3f(x, y, z);
	gs_matrix_rotaa4f(1.0f, 0.0f, 0.0f, rx);
	gs_matrix_rotaa4f(0.0f, 1.0f, 0.0f, ry);
	gs_matrix_rotaa4f(0.0f, 0.0f, 1.0f, rz);
	gs_matrix_scale3f(sx, sy, sz);

	/* gs_effect_loop clears every effect parameter when the fullscreen
	 * technique ends. Rebind after the object's matrix is active so the
	 * mesh pass receives textures, controls and the correct ViewProj. */
	vjlink_effect_bind_uniforms(entry, input_tex, prev_tex, width, height);
	if (entry->p_has_input)
		gs_effect_set_float(entry->p_has_input,
		                    has_real_input ? 1.0f : 0.0f);
	vjlink_effect_bind_custom_params(entry,
		(const float (*)[4])node->param_values);
	bind_chain_audio_activation(entry);
	if (strcmp(entry->id, "screen_ring") == 0) {
		uint64_t now_ns = os_gettime_ns();
		float local_time = node->activated_at_ns &&
		                   now_ns >= node->activated_at_ns
			? (float)((double)(now_ns - node->activated_at_ns) *
			          0.000000001)
			: vjlink_get_context()->elapsed_time;
		set_effect_float_by_name(entry, "halo_time", local_time);
	}
	bind_mesh_controls(entry, kind, lane, alpha);
	set_effect_float_by_name(entry, "mesh_text_scroll", text_scroll);

	while (gs_effect_loop(entry->effect, "DrawMesh")) {
		vjlink_mesh_draw(mesh);
	}

	gs_matrix_pop();
}

/* Constant spin in degrees (speed * 60 deg/s), wrapped in double precision */
static float spin_deg(double t, float speed)
{
	return (float)fmod(t * (double)speed * 60.0, 360.0);
}

static bool render_effect_node_3d_scene(struct vjlink_compositor *comp,
                                        struct vjlink_effect_node *node,
                                        gs_texture_t *input_tex,
                                        gs_texture_t *prev_tex,
                                        bool has_real_input)
{
	if (!comp || !node || !node->entry || !node->enabled || !comp->engine3d)
		return false;

	if (!vjlink_effect_ensure_loaded(node->entry)) {
		gs_texrender_reset(node->output);
		if (gs_texrender_begin(node->output, comp->width, comp->height)) {
			struct vec4 clear_color;
			vec4_zero(&clear_color);
			gs_clear(GS_CLEAR_COLOR | GS_CLEAR_DEPTH, &clear_color, 1.0f, 0);
			gs_texrender_end(node->output);
		}
		return true;
	}

	vjlink_engine3d_create_meshes(comp->engine3d);

	gs_texrender_reset(node->output);
	if (!gs_texrender_begin(node->output, comp->width, comp->height))
		return false;

	struct vec4 clear_color;
	float clear_alpha = comp->transparent_bg ? 0.0f : 1.0f;
	vec4_set(&clear_color, 0.0f, 0.0f, 0.0f, clear_alpha);
	gs_clear(GS_CLEAR_COLOR | GS_CLEAR_DEPTH, &clear_color, 1.0f, 0);

	vjlink_effect_bind_uniforms(node->entry, input_tex, prev_tex,
	                            comp->width, comp->height);
	if (node->entry->p_has_input)
		gs_effect_set_float(node->entry->p_has_input,
		                    has_real_input ? 1.0f : 0.0f);
	vjlink_effect_bind_custom_params(node->entry,
		(const float (*)[4])node->param_values);
	bind_chain_audio_activation(node->entry);

	bool is_screen_ring = strcmp(node->entry->id, "screen_ring") == 0;
	struct vjlink_context *ctx = vjlink_get_context();
	uint64_t now_ns = os_gettime_ns();
	float halo_time = node->activated_at_ns && now_ns >= node->activated_at_ns
		? (float)((double)(now_ns - node->activated_at_ns) * 0.000000001)
		: ctx->elapsed_time;
	if (strcmp(comp->engine3d->custom_logo_path, ctx->logo_mesh_path) != 0)
		vjlink_engine3d_load_logo_mesh(comp->engine3d, ctx->logo_mesh_path);
	bool baked_logo = comp->engine3d->custom_logo.created;

	/* No-black safety: draw the shader's proven fullscreen path first.
	 * If a GPU/driver rejects the mesh pass, the user still sees a usable
	 * visual instead of a black frame. Meshes are then layered on top. */
	gs_blend_state_push();
	gs_enable_blending(false);
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
	set_effect_float_by_name(node->entry, "true3d_mode",
	                         is_screen_ring ? 1.0f : 0.0f);
	set_effect_float_by_name(node->entry, "halo_time", halo_time);
	set_effect_float_by_name(node->entry, "mesh_scene_mix", is_screen_ring ? 1.0f : 0.0f);
	set_effect_float_by_name(node->entry, "baked_logo_active", baked_logo ? 1.0f : 0.0f);
	if (is_screen_ring || !baked_logo)
		draw_fullscreen_effect_draw(node->entry, comp->width, comp->height);
	gs_blend_state_pop();
	/* The fullscreen backdrop can write z even when it only supplies color.
	 * Start the spatial scene with a fresh depth buffer so its text and logo
	 * can pass LEQUAL and occlude one another by actual camera distance. */
	gs_clear(GS_CLEAR_DEPTH, &clear_color, 1.0f, 0);

	float beat = powf(clampf_local(1.0f - ctx->beat_phase, 0.0f, 1.0f), 3.0f);
	float hit = fmaxf(fmaxf(ctx->kick_onset, ctx->snare_onset * 0.55f),
	                  beat * ctx->bands[0]);
	float react = node_param_value(node, "audio_react", 0.8f);
	float bounce_enabled = node_param_value(node, "beat_bounce", 1.0f) > 0.5f;
	float bounce = bounce_enabled ? hit * react : 0.0f;
	float aspect = (float)comp->width / fmaxf((float)comp->height, 1.0f);

	enum gs_cull_mode old_cull = gs_get_cull_mode();
	gs_blend_state_push();
	gs_enable_blending(true);
	gs_blend_function(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA);
	gs_set_cull_mode(GS_NEITHER);
	gs_enable_depth_test(true);
	gs_depth_function(GS_LEQUAL);

	gs_perspective(is_screen_ring ? 54.0f : 48.0f, aspect, 0.05f, 100.0f);

	struct vjlink_mesh *cube = vjlink_engine3d_get_mesh(comp->engine3d,
	                                                    VJLINK_MESH_CUBE);
	struct vjlink_mesh *logo_mesh = baked_logo
		? &comp->engine3d->custom_logo : cube;
	float logo_mesh_kind = baked_logo ? 4.0f : 1.0f;

	/* Mesh motion follows the effect clock (SPEED macro) like the shader,
	 * and stays precise after hours of runtime */
	float t = (float)ctx->fx_time_d;
	double td = ctx->fx_time_d;

	if (is_screen_ring) {
		/* Each line of type is attached to a separate dark 3D ring. Draw
		 * back to front so nearer carrier bands naturally hide farther ones. */
		struct vjlink_mesh *text_ring = vjlink_engine3d_get_mesh(
			comp->engine3d, VJLINK_MESH_CYLINDER);
		int count = (int)clampf_local(
			node_param_value(node, "screen_count", 3.0f), 1.0f, 5.0f);
		float orbit = node_param_value(node, "screen_orbit_speed", 1.33f);
		int audio_band = (int)node_param_value(node, "ring_audio_band", 5.0f);
		float audio_level = 0.0f;
		if (audio_band >= 1 && audio_band <= 4)
			audio_level = ctx->bands[audio_band - 1];
		else if (audio_band == 5)
			audio_level = ctx->rms * 2.0f;
		float audio_response = node_param_value(
			node, "ring_audio_response", 0.65f);
		float elapsed = node->halo_ring_last_ns &&
		                now_ns >= node->halo_ring_last_ns
			? (float)((double)(now_ns - node->halo_ring_last_ns) *
			          0.000000001)
			: 0.0f;
		node->halo_ring_last_ns = now_ns;
		node->halo_ring_phase += orbit *
			(1.0f + audio_response *
			 clampf_local(audio_level, 0.0f, 1.0f) * 2.0f) *
			clampf_local(elapsed, 0.0f, 0.10f);
		if (fabsf(node->halo_ring_phase) > 6.2831853f)
			node->halo_ring_phase = fmodf(node->halo_ring_phase,
			                               6.2831853f);
		float ring_phase = node->halo_ring_phase;
		float swing = node_param_value(node, "screen_swing", 0.28f);
		bool random_tilt = node_param_value(node,
			"ring_tilt_random", 0.0f) > 0.5f;
		bool beat_jump = node_param_value(node,
			"ring_tilt_style", 0.0f) > 0.5f;
		float spread = node_param_value(node, "screen_spacing", 0.34f);
		float depth_spread = node_param_value(node, "screen_depth", 1.05f);
		float text_scale = node_param_value(node, "screen_text_scale", 1.0f);
		float ring_size = node_param_value(node, "screen_gap", 1.18f);
		float tilt = node_param_value(node, "screen_tilt", 25.0f);
		float t = halo_time;
		float exposure = halo_reference_exposure(t);
		/* Cut layer: hits briefly dim the typography together with the
		 * backdrop's temporal cuts; text layer pulses ring geometry. */
		float cut_level = halo_layer_audio(node, ctx, "cut_audio_src", 7.0f,
		                                   "cut_audio_amt", 0.35f);
		exposure *= 1.0f - 0.65f * clampf_local((cut_level - 0.30f) * 1.6f,
		                                        0.0f, 1.0f);
		float text_level = halo_layer_audio(node, ctx, "text_audio_src", 6.0f,
		                                    "text_audio_amt", 0.5f);
		float vertical_control = node_param_value(
			node, "screen_y_motion", 0.42f);
		float vertical_sweep =
			(0.22f * sinf(t * 0.62f) + 0.10f * sinf(t * 1.11f)) *
			(vertical_control / 0.42f);
		float group_y = -0.05f + vertical_sweep * 0.48f;
		float ring_band_height = node_param_value(
			node, "screen_height", 0.48f);
		/* In all 158 reference frames the ring band stays inside roughly
		 * 10-88 % of the frame WIDTH, both curved ends visible. Size the
		 * nearest ring from the canvas aspect so its widest projected
		 * point lands at Ring Screen Width; a fixed diameter left 16:9
		 * canvases (narrower than the 2.5:1 GIF) with rings off-screen.
		 * For a circle of radius r centered at distance d the widest view
		 * tangent is r / sqrt(d^2 - r^2). */
		float screen_fraction = clampf_local(node_param_value(
			node, "ring_screen_width", 0.78f), 0.2f, 1.4f);
		float edge_tan = screen_fraction * tanf(27.0f * VJLINK_DEG_TO_RAD) *
		                 aspect;
		float fitted_diameter = 2.0f * 5.20f * edge_tan /
		                        sqrtf(1.0f + edge_tan * edge_tan);
		/* Ring Size stays a relative multiplier around its default. */
		float size_factor = (4.35f + ring_size * 0.38f) /
		                    (4.35f + 1.18f * 0.38f);
		/* Moves rings and logo together so the logo stays concentric. */
		float halo_ring_y_offset = node_param_value(
			node, "ring_y_offset", -0.02f);
		/* Negative = viewed from above (near words low). The reference
		 * pitch curve alternates above/below; the offset adds to it. */
		float pitch_offset_deg = node_param_value(
			node, "ring_view_pitch", 0.0f);
		float reference_tilt = node_param_value(
			node, "ring_reference_tilt", 1.0f);
		/* Ring Motion Mode: Group moves every ring with one phase and
		 * the Ring 1 Wobble strength; Individual gives each ring its own
		 * phase through the reference curves and its own Wobble. */
		static const char *wobble_params[] = {
			"ring_wobble_1", "ring_wobble_2", "ring_wobble_3",
			"ring_wobble_4", "ring_wobble_5"};
		static const float wobble_defaults[] = {
			1.0f, 0.6f, 1.35f, 0.8f, 1.15f};
		bool individual_motion = node_param_value(
			node, "ring_motion_mode", 1.0f) > 0.5f;
		float swing_scale = clampf_local(swing / 0.28f, 0.0f, 2.5f);
		float ring_height = (0.16f + ring_band_height * 0.25f) *
		                    text_scale *
		                    (1.0f + text_level * 0.16f);
		float ring_diameter = fitted_diameter * size_factor *
		                      (1.0f + text_level * 0.04f);
		/* The shader repeats words by diameter so glyphs keep their aspect
		 * (4.79 = the original fixed diameter). */
		set_effect_float_by_name(node->entry, "ring_view_scale",
		                         fitted_diameter * size_factor / 4.79f);
		/* The rings share the logo's center. Each farther ring must have a
		 * visibly smaller projected radius; depth alone let their carrier
		 * bands collapse into one dark shape. Pair controls affect both
		 * depth and radius without shifting any center. */
		const char *gap_params[] = {
			"ring_gap_12", "ring_gap_23", "ring_gap_34", "ring_gap_45"};
		float base_gap = 0.45f + depth_spread * 0.12f + spread * 0.50f;
		float radius_step = clampf_local(0.92f - spread * 0.24f,
			0.58f, 0.94f);
		for (int layer = count - 1; layer >= 0; --layer) {
			float depth = (float)layer;
			float centered = depth - (float)(count - 1) * 0.5f;
			/* Larger rings tilt their near side toward the top edge; keep
			 * the whole band inside the frame like the reference. */
			int wi = layer < 5 ? layer : 4;
			float wobble = individual_motion
				? node_param_value(node, wobble_params[wi], wobble_defaults[wi])
				: node_param_value(node, wobble_params[0], wobble_defaults[0]);
			wobble = clampf_local(wobble, 0.0f, 3.0f);
			/* Individual rings run through the reference loop offset in
			 * time; Group keeps them on one phase. */
			float motion_depth = individual_motion ? depth : 0.0f;
			float lt = t + motion_depth * 1.37f;
			float ring_sweep =
				(0.22f * sinf(lt * 0.62f + motion_depth * 1.9f) +
				 0.10f * sinf(lt * 1.11f + motion_depth * 0.7f)) *
				(vertical_control / 0.42f) * wobble;
			float y = -0.05f + ring_sweep * 0.48f + halo_ring_y_offset;
			float ring_view_pitch = (pitch_offset_deg +
				halo_reference_pitch(lt) * reference_tilt * wobble) *
				VJLINK_DEG_TO_RAD;
			float ring_roll_motion = halo_reference_roll(lt) *
			                         swing_scale * wobble;
			float distance = 5.20f;
			float radius_scale = 1.0f;
			for (int gap = 0; gap < layer; ++gap) {
				float pair_spacing = clampf_local(node_param_value(
					node, gap_params[gap], 1.0f), 0.4f, 2.0f);
				distance += base_gap * pair_spacing;
				radius_scale *= powf(radius_step, pair_spacing);
			}
			float z = -distance;
			float diameter = ring_diameter * radius_scale;
			/* Reference: near (large) words sit low, far words high, i.e.
			 * the camera looks down onto the rings. */
			float pitch = ring_view_pitch + ((layer % 2) ? 0.04f : -0.04f) +
			              sinf(t * (0.51f + motion_depth * 0.08f) +
			                   motion_depth * 1.7f) * swing * 0.35f * wobble;
			float text_scroll =
				(ring_phase * (0.80f + depth * 0.13f) +
				 depth * 1.13f) / 6.2831853f;
			float roll = (-(tilt - 25.0f) * 0.72f - 5.0f +
			              ring_roll_motion * (0.62f + motion_depth * 0.17f) +
			              sinf(t * (0.74f + motion_depth * 0.09f) +
			                   motion_depth * 2.1f) * swing * 26.0f * wobble +
			              centered * 5.0f) * VJLINK_DEG_TO_RAD;
			if (random_tilt) {
				uint32_t step = beat_jump ? ctx->beat_count :
				                (uint32_t)floorf(t * 0.82f);
				float blend = beat_jump ? 0.0f :
				              t * 0.82f - floorf(t * 0.82f);
				blend = blend * blend * (3.0f - 2.0f * blend);
				uint32_t seed = (uint32_t)(layer + 1) * 0x9e3779b9U;
				float target_roll = halo_random_signed(seed ^
					(step * 0x85ebca6bU));
				float target_pitch = halo_random_signed(seed ^
					(step * 0xc2b2ae35U) ^ 0x27d4eb2dU);
				if (!beat_jump) {
					target_roll += (halo_random_signed(seed ^
						((step + 1) * 0x85ebca6bU)) -
						target_roll) * blend;
					target_pitch += (halo_random_signed(seed ^
						((step + 1) * 0xc2b2ae35U) ^
						0x27d4eb2dU) - target_pitch) * blend;
				}
				roll = (-(tilt - 25.0f) * 0.38f - 5.0f +
				        target_roll * swing * 55.0f * wobble) *
				       VJLINK_DEG_TO_RAD;
				pitch = target_pitch * swing * 0.72f * wobble;
			}
			float alpha = exposure * powf(0.89f, depth);
			draw_mesh_object(node, text_ring, input_tex, prev_tex,
			                 comp->width, comp->height, has_real_input,
			                 2.2f, (float)((layer % 4) + 1), alpha,
			                 text_scroll,
			                 0.0f, y, z,
			                 diameter, ring_height, diameter,
			                 pitch, 0.0f, roll);
		}

		float logo_size = node_param_value(node, "logo_size", 0.42f);
		float pulse = node_param_value(node, "beat_pulse", 0.68f);
		float logo_spin_y = node_param_value(node, "logo_spin_y", 0.28f);
		float logo_sway_angle = node_param_value(node,
			"logo_sway_angle", 40.0f);
		float logo_yaw = sinf(t * (0.75f + fabsf(logo_spin_y) * 2.0f)) *
		                 logo_sway_angle * VJLINK_DEG_TO_RAD;
		float logo_level = halo_layer_audio(node, ctx, "logo_audio_src", 5.0f,
			NULL, 1.0f);
		float logo_alpha = clampf_local(
			exposure * (0.78f +
			 node_param_value(node, "logo_audio_brightness", 0.6f) *
			 (clampf_local(logo_level, 0.0f, 1.0f) * 0.48f +
			  hit * react * pulse * 0.30f)),
			0.0f, 1.0f);
		/* The enlarged rings reach z = -1.35 in front; place the logo
		 * ahead of that band and shrink it to keep its projected size. */
		const float logo_z = 1.15f;
		const float logo_depth_scale = logo_z / 2.15f;
		/* Default: logo fixed at screen center. Being much nearer to the
		 * camera, following the rings' vertical sweep amplified it ~4.5x
		 * and pushed the logo toward the top edge. */
		float logo_follow = clampf_local(node_param_value(
			node, "logo_follow_rings", 0.0f), 0.0f, 1.0f);
		float logo_y = node_param_value(node, "logo_y_offset", 0.0f) *
		               logo_depth_scale +
		               logo_follow * (group_y + halo_ring_y_offset) *
		               (logo_z / 5.20f);
		/* A bright placeholder torus was dominating the image as a white
		 * donut. Only render a center object when an actual baked mesh exists.
		 * Workshop meshes use Y-up; OBS projects positive Y downward here. */
		if (baked_logo) draw_mesh_object(node, logo_mesh, input_tex, prev_tex,
		                 comp->width, comp->height, has_real_input,
		                 logo_mesh_kind, 0.0f, logo_alpha, 0.0f,
		                 0.0f, logo_y,
		                 -(logo_z - bounce * 0.28f * logo_depth_scale),
		                 logo_size * 1.8f * logo_depth_scale * (1.0f + bounce * 0.18f),
		                 -logo_size * 1.8f * logo_depth_scale * (1.0f + bounce * 0.18f),
		                 logo_size * 1.8f * logo_depth_scale * (1.0f + bounce * 0.18f),
		                 0.0f, logo_yaw, 0.0f);
	} else {
		float size = node_param_value(node, "size", 0.38f);
		float depth = node_param_value(node, "depth", 0.62f);
		float px = node_param_value(node, "position_x", 0.0f);
		float py = node_param_value(node, "position_y", 0.0f);
		float spin = node_param_value(node, "spin_speed", 0.0f);
		float auto_rotate = node_param_value(node, "auto_rotate", 0.2f);
		float rx = (node_param_value(node, "rotation_x", -18.0f) +
		            sinf(t * 0.31f) * auto_rotate * 10.0f) *
		           VJLINK_DEG_TO_RAD;
		float ry = (node_param_value(node, "rotation_y", 28.0f) +
		            cosf(t * 0.27f) * auto_rotate * 12.0f) *
		           VJLINK_DEG_TO_RAD;
		float rz = (node_param_value(node, "rotation_z", 0.0f) +
		            spin_deg(td, spin)) * VJLINK_DEG_TO_RAD;
		float s = size * 3.2f * (1.0f + bounce * 0.16f);
		float d = 0.18f + depth * 0.42f * (1.0f + hit * react * 0.22f);

		draw_mesh_object(node, logo_mesh, input_tex, prev_tex,
		                 comp->width, comp->height, has_real_input,
		                 logo_mesh_kind, 0.0f, 1.0f, 0.0f,
		                 px * 2.0f, py * 1.2f, -(2.65f - bounce * 0.3f),
		                 s, baked_logo ? -s : s, d, rx, ry, rz);
	}

	gs_enable_depth_test(false);
	gs_set_cull_mode(old_cull);

	set_effect_float_by_name(node->entry, "true3d_mode", 0.0f);
	set_effect_float_by_name(node->entry, "mesh_scene_mix", 0.0f);

	gs_blend_state_pop();
	gs_texrender_end(node->output);
	return true;
}

static void render_effect_node(struct vjlink_compositor *comp,
                               struct vjlink_effect_node *node,
                               gs_texture_t *input_tex,
                               gs_texture_t *prev_tex,
                               bool has_real_input)
{
	if (!node->entry || !node->enabled)
		return;

	/* Ensure shader is compiled */
	if (!vjlink_effect_ensure_loaded(node->entry)) {
		/* Avoid showing a stale render target from the previous effect
		 * when a shader fails or is still compiling. */
		gs_texrender_reset(node->output);
		if (gs_texrender_begin(node->output, comp->width, comp->height)) {
			struct vec4 clear_color;
			vec4_zero(&clear_color);
			gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
			gs_texrender_end(node->output);
		}
		return;
	}

	/* Begin rendering to this node's render target */
	gs_texrender_reset(node->output);
	if (!gs_texrender_begin(node->output, comp->width, comp->height))
		return;

	/* Clear render target.
	 * When transparent_bg is on, clear to alpha=0 so dark areas
	 * become see-through (other OBS sources show behind). */
	struct vec4 clear_color;
	float clear_alpha = comp->transparent_bg ? 0.0f : 1.0f;
	vec4_set(&clear_color, 0.0f, 0.0f, 0.0f, clear_alpha);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);

	/* Set up orthographic projection */
	gs_ortho(0.0f, (float)comp->width, 0.0f, (float)comp->height,
	         -100.0f, 100.0f);
	gs_matrix_identity();

	/* No blending inside texrender - direct write (shader controls alpha) */
	gs_blend_state_push();
	gs_reset_blend_state();
	gs_enable_blending(false);
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	/* Bind standard uniforms */
	vjlink_effect_bind_uniforms(node->entry, input_tex, prev_tex,
	                            comp->width, comp->height);

	/* Dual-mode shaders use this to choose generator or filter mode. */
	if (node->entry->p_has_input)
		gs_effect_set_float(node->entry->p_has_input,
		                    has_real_input ? 1.0f : 0.0f);

	/* Bind custom parameter values */
	vjlink_effect_bind_custom_params(node->entry,
		(const float (*)[4])node->param_values);

	/* For flash/strobe effects in the main chain: auto-set band_activation
	 * from audio so they work without per-band assignment. */
	bind_chain_audio_activation(node->entry);

	/* Draw full-screen quad with custom effect */
	while (gs_effect_loop(node->entry->effect, "Draw")) {
		gs_draw_sprite(NULL, 0, comp->width, comp->height);
	}

	gs_blend_state_pop();

	gs_texrender_end(node->output);
}

static bool ensure_blend_effect(struct vjlink_compositor *comp)
{
	if (comp->blend_effect)
		return true;
	if (comp->blend_load_failed)
		return false;

	char *path = obs_module_file("effects/common/vjlink_blend.effect");
	if (path) {
		char *errors = NULL;
		comp->blend_effect = gs_effect_create_from_file(path, &errors);
		if (!comp->blend_effect)
			blog(LOG_ERROR, "[VJLink] Failed to load vjlink_blend: %s",
			     errors ? errors : "unknown");
		bfree(errors);
		bfree(path);
	}

	if (!comp->blend_effect) {
		comp->blend_load_failed = true;
		return false;
	}

	comp->blend_image = gs_effect_get_param_by_name(comp->blend_effect, "image");
	comp->blend_base = gs_effect_get_param_by_name(comp->blend_effect, "base_tex");
	comp->blend_opacity = gs_effect_get_param_by_name(comp->blend_effect, "opacity");
	comp->blend_mode_param = gs_effect_get_param_by_name(comp->blend_effect, "blend_mode");
	return true;
}

/*
 * Composite a stacked chain layer over the chain result so far using the
 * node's blend mode and opacity. Returns the composite texture, or the
 * layer texture unchanged if blending is unavailable.
 */
static gs_texture_t *blend_chain_layer(struct vjlink_compositor *comp,
                                       gs_texture_t *base,
                                       gs_texture_t *layer,
                                       enum vjlink_blend_mode mode,
                                       float alpha, int target_idx)
{
	if (!base || !layer || !ensure_blend_effect(comp))
		return layer;

	gs_texrender_t **target = &comp->blend_targets[target_idx & 1];
	if (!*target)
		*target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	if (!*target)
		return layer;

	gs_texrender_reset(*target);
	if (!gs_texrender_begin(*target, comp->width, comp->height))
		return layer;

	struct vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho(0.0f, (float)comp->width, 0.0f, (float)comp->height,
	         -1.0f, 1.0f);
	gs_matrix_identity();

	gs_blend_state_push();
	gs_enable_blending(false);

	gs_effect_set_texture(comp->blend_image, layer);
	gs_effect_set_texture(comp->blend_base, base);
	gs_effect_set_float(comp->blend_opacity, clampf_local(alpha, 0.0f, 1.0f));
	gs_effect_set_float(comp->blend_mode_param, (float)mode);
	while (gs_effect_loop(comp->blend_effect, "Blend")) {
		gs_draw_sprite(layer, 0, comp->width, comp->height);
	}

	gs_blend_state_pop();
	gs_texrender_end(*target);

	gs_texture_t *out = gs_texrender_get_texture(*target);
	return out ? out : layer;
}

static void set_master_float(gs_effect_t *e, const char *name, float v)
{
	gs_eparam_t *p = gs_effect_get_param_by_name(e, name);
	if (p)
		gs_effect_set_float(p, v);
}

/*
 * Pro macros (energy/chaos/color) and the genre palette as a global post
 * pass. Most shaders don't read macro_* / palette_id, so these controls
 * used to change nothing for them. A part is skipped when any active
 * chain shader already applies it itself (no double effect), and the
 * whole pass is skipped while everything is neutral.
 */
static gs_texture_t *apply_master_pass(struct vjlink_compositor *comp,
                                       gs_texture_t *input)
{
	struct vjlink_context *ctx = vjlink_get_context();
	if (!input)
		return input;

	bool own_energy = false, own_chaos = false, own_color = false;
	bool own_palette = false;
	for (uint32_t i = 0; i < comp->chain_length; i++) {
		const struct vjlink_effect_entry *e = comp->chain[i].entry;
		if (!e || !comp->chain[i].enabled)
			continue;
		own_energy |= e->p_macro_energy != NULL;
		own_chaos |= e->p_macro_chaos != NULL;
		own_color |= e->p_macro_color != NULL;
		own_palette |= e->p_palette_id != NULL;
	}

	bool do_energy = !own_energy && fabsf(ctx->macro_energy - 0.5f) > 0.005f;
	bool do_chaos = !own_chaos && ctx->macro_chaos > 0.001f;
	bool do_color = !own_color && fabsf(ctx->macro_color - 0.5f) > 0.005f;
	bool do_palette = !own_palette && ctx->palette_id > 0;
	if (!do_energy && !do_chaos && !do_color && !do_palette)
		return input;

	if (!comp->master_effect && !comp->master_load_failed) {
		char *path = obs_module_file("effects/common/vjlink_master.effect");
		if (path) {
			char *errors = NULL;
			comp->master_effect = gs_effect_create_from_file(path, &errors);
			if (!comp->master_effect)
				blog(LOG_ERROR, "[VJLink] Failed to load vjlink_master: %s",
				     errors ? errors : "unknown");
			bfree(errors);
			bfree(path);
		}
		if (!comp->master_effect)
			comp->master_load_failed = true;
	}
	if (!comp->master_effect)
		return input;
	if (!comp->master_target)
		comp->master_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	if (!comp->master_target)
		return input;

	gs_texrender_reset(comp->master_target);
	if (!gs_texrender_begin(comp->master_target, comp->width, comp->height))
		return input;

	struct vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho(0.0f, (float)comp->width, 0.0f, (float)comp->height, -1.0f, 1.0f);
	gs_matrix_identity();

	gs_blend_state_push();
	gs_enable_blending(false);

	gs_effect_t *e = comp->master_effect;
	gs_effect_set_texture(gs_effect_get_param_by_name(e, "image"), input);
	{
		struct vec2 res;
		vec2_set(&res, (float)comp->width, (float)comp->height);
		gs_eparam_t *p = gs_effect_get_param_by_name(e, "resolution");
		if (p)
			gs_effect_set_vec2(p, &res);
		struct vec4 b;
		vec4_set(&b, ctx->bands[0], ctx->bands[1], ctx->bands[2], ctx->bands[3]);
		p = gs_effect_get_param_by_name(e, "bands");
		if (p)
			gs_effect_set_vec4(p, &b);
	}
	set_master_float(e, "time", ctx->elapsed_time);
	set_master_float(e, "macro_energy", ctx->macro_energy);
	set_master_float(e, "macro_chaos", ctx->macro_chaos);
	set_master_float(e, "macro_color", ctx->macro_color);
	set_master_float(e, "palette_id", (float)ctx->palette_id);
	set_master_float(e, "apply_energy", do_energy ? 1.0f : 0.0f);
	set_master_float(e, "apply_chaos", do_chaos ? 1.0f : 0.0f);
	set_master_float(e, "apply_color", do_color ? 1.0f : 0.0f);
	set_master_float(e, "apply_palette", do_palette ? 1.0f : 0.0f);

	while (gs_effect_loop(e, "Draw")) {
		gs_draw_sprite(input, 0, comp->width, comp->height);
	}

	gs_blend_state_pop();
	gs_texrender_end(comp->master_target);

	gs_texture_t *out = gs_texrender_get_texture(comp->master_target);
	return out ? out : input;
}

gs_texture_t *vjlink_compositor_get_feedback_tex(struct vjlink_compositor *comp)
{
	if (!comp)
		return NULL;

	/* Return the "previous" feedback buffer's texture */
	gs_texrender_t *prev_buf = comp->feedback_current
		? comp->feedback_a : comp->feedback_b;
	return gs_texrender_get_texture(prev_buf);
}

gs_texture_t *vjlink_compositor_render(struct vjlink_compositor *comp,
                                       gs_texture_t *base_tex)
{
	if (!comp)
		return NULL;

	struct vjlink_context *ctx = vjlink_get_context();

	/* Ensure audio texture is uploaded */
	if (!ctx->audio_texture_created)
		vjlink_audio_texture_create();
	vjlink_audio_texture_upload();

	/* Hot-reload check: scan active effects every ~120 frames */
	{
		static volatile long reload_counter = 0;
		long count = ++reload_counter;
		if (count >= 120) {
			reload_counter = 0;
			for (uint32_t i = 0; i < comp->chain_length; i++) {
				if (comp->chain[i].entry)
					vjlink_effect_check_hot_reload(comp->chain[i].entry);
			}
			for (int b = 0; b < VJLINK_NUM_BANDS; b++) {
				if (comp->band_fx.slots[b].entry)
					vjlink_effect_check_hot_reload(comp->band_fx.slots[b].entry);
			}
		}
	}

	/* Check if there's anything to render */
	bool has_chain = comp->chain_length > 0;
	bool has_base = (base_tex != NULL);
	bool has_band_fx = false;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		if (comp->band_fx.slots[i].enabled) {
			has_band_fx = true;
			break;
		}
	}

	/* Nothing to render: return media base if present, otherwise NULL
	 * (compositor stays transparent). */
	if (!has_chain && !has_band_fx) {
		comp->wall_output = base_tex;
		return base_tex;
	}

	/* When transparent_bg is on and only band effects are active (no chain),
	 * use NULL as prev_output so band effects render over transparency
	 * instead of opaque black. */
	gs_texture_t *feedback_tex = vjlink_compositor_get_feedback_tex(comp);
	if (!feedback_tex)
		feedback_tex = comp->seed_tex;
	gs_texture_t *prev_output = NULL;

	if (has_chain) {
		prev_output = has_base ? base_tex : feedback_tex;
	} else {
		/* No chain: band effects start from an empty base.
		 * Never reuse feedback_tex here — it still holds the last
		 * rendered frame from a previously-active effect, which would
		 * make a cleared main effect appear frozen on screen. */
		prev_output = base_tex;
	}

	/* Render each effect in the chain */
	int blend_target_idx = 0;
	uint32_t rendered_layers = 0;
	for (uint32_t i = 0; i < comp->chain_length; i++) {
		struct vjlink_effect_node *node = &comp->chain[i];
		if (!node->enabled)
			continue;

		gs_texture_t *chain_so_far = prev_output;

		bool node_has_input = has_base || (i > 0);
		if (node_uses_true3d_mesh(node)) {
			if (!render_effect_node_3d_scene(comp, node, prev_output,
			                                 feedback_tex, node_has_input))
				render_effect_node(comp, node, prev_output,
				                   feedback_tex, node_has_input);
		} else {
			render_effect_node(comp, node, prev_output, feedback_tex,
			                   node_has_input);
		}

		gs_texture_t *layer_tex = gs_texrender_get_texture(node->output);

		/* Stacked layers (2nd and later) honour their blend mode and
		 * opacity. Before, every layer simply replaced the previous
		 * one, so blend/alpha from the UI, SetChain and presets had
		 * no effect and only the last generator was visible. The
		 * first layer keeps replace semantics (it would otherwise
		 * blend over last frame's feedback and accumulate). */
		if (rendered_layers > 0 && chain_so_far && layer_tex &&
		    !(node->blend_mode == VJLINK_BLEND_NORMAL &&
		      node->blend_alpha >= 0.999f)) {
			layer_tex = blend_chain_layer(comp, chain_so_far, layer_tex,
			                              node->blend_mode,
			                              node->blend_alpha,
			                              blend_target_idx++);
		}

		prev_output = layer_tex;
		rendered_layers++;
	}

	/* Copy chain output to feedback buffer BEFORE band effects.
	 * Band effects are ephemeral overlays (flash/strobe) that should
	 * NOT persist in the feedback loop, otherwise they accumulate.
	 * Only copy if chain rendered something (prev_output != NULL) and
	 * the feedback is actually read next frame: by a prev_tex shader,
	 * or as the input of a filter-style first layer without media. */
	bool need_feedback = false;
	{
		bool first = true;
		for (uint32_t i = 0; i < comp->chain_length; i++) {
			const struct vjlink_effect_node *n = &comp->chain[i];
			if (!n->enabled || !n->entry)
				continue;
			if (n->entry->p_prev_tex)
				need_feedback = true;
			if (first && !has_base &&
			    (n->entry->p_image || n->entry->p_input_tex))
				need_feedback = true;
			first = false;
		}
	}
	if (prev_output && has_chain && need_feedback) {
		gs_texrender_t *current_fb = comp->feedback_current
			? comp->feedback_b : comp->feedback_a;

		gs_texrender_reset(current_fb);
		if (gs_texrender_begin(current_fb, comp->width, comp->height)) {
			struct vec4 clear;
			vec4_zero(&clear);
			gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);

			gs_ortho(0.0f, (float)comp->width, 0.0f,
			         (float)comp->height, -1.0f, 1.0f);
			gs_matrix_identity();

			gs_effect_t *default_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
			if (!comp->cached_default_image)
				comp->cached_default_image =
					gs_effect_get_param_by_name(default_effect, "image");
			gs_effect_set_texture(comp->cached_default_image, prev_output);

			/* Plain copy: with OBS' default SRCALPHA blend the
			 * feedback frame was stored as RGB * alpha, so trails
			 * and prev_tex effects read a darkened previous frame */
			gs_blend_state_push();
			gs_enable_blending(false);
			while (gs_effect_loop(default_effect, "Draw")) {
				gs_draw_sprite(prev_output, 0,
				               comp->width, comp->height);
			}
			gs_blend_state_pop();

			gs_texrender_end(current_fb);
		}

		/* Swap feedback buffers */
		comp->feedback_current = !comp->feedback_current;
	}

	/* Pro macros + palette (after the feedback copy so they don't
	 * accumulate frame over frame, before the band overlays) */
	if (has_chain)
		prev_output = apply_master_pass(comp, prev_output);

	/* Render per-band effects (flash/strobe overlays) AFTER feedback copy.
	 * These are ephemeral: visible only while audio exceeds threshold,
	 * they don't feed back into next frame.
	 * When transparent_bg is on and no chain, prev_output may be NULL -
	 * band_effects_render handles this by starting from transparent. */
	prev_output = vjlink_band_effects_render(&comp->band_fx, prev_output);

	/* Luma-to-alpha post-process: when transparent_bg is on, convert
	 * opaque generative output to proper alpha (dark areas → transparent).
	 * This fixes ALL effects at once without modifying each shader. */
	if (comp->transparent_bg && prev_output) {
		/* Lazy-load the luma_alpha effect */
		if (!comp->luma_alpha_effect) {
			char *path = obs_module_file("effects/common/luma_alpha.effect");
			if (path) {
				char *errors = NULL;
				comp->luma_alpha_effect = gs_effect_create_from_file(path, &errors);
				if (comp->luma_alpha_effect) {
					comp->luma_alpha_image = gs_effect_get_param_by_name(
						comp->luma_alpha_effect, "image");
					blog(LOG_INFO, "[VJLink] luma_alpha effect loaded");
				} else {
					blog(LOG_ERROR, "[VJLink] Failed to load luma_alpha: %s",
					     errors ? errors : "unknown");
				}
				bfree(errors);
				bfree(path);
			}
			if (!comp->luma_alpha_target)
				comp->luma_alpha_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		}

		if (comp->luma_alpha_effect && comp->luma_alpha_target) {
			gs_texrender_reset(comp->luma_alpha_target);
			if (gs_texrender_begin(comp->luma_alpha_target, comp->width, comp->height)) {
				struct vec4 clear;
				vec4_zero(&clear);
				gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
				gs_ortho(0.0f, (float)comp->width, 0.0f,
				         (float)comp->height, -1.0f, 1.0f);
				gs_matrix_identity();

				gs_blend_state_push();
				gs_enable_blending(false);

				bind_internal_effect_defaults(comp->luma_alpha_effect,
				                              prev_output);
				gs_effect_set_texture(comp->luma_alpha_image, prev_output);
				while (gs_effect_loop(comp->luma_alpha_effect, "Draw")) {
					gs_draw_sprite(prev_output, 0, comp->width, comp->height);
				}

				gs_blend_state_pop();
				gs_texrender_end(comp->luma_alpha_target);

				prev_output = gs_texrender_get_texture(comp->luma_alpha_target);
			}
		}
	}

	comp->wall_output = prev_output;

	/* Debug overlay: band bars, beat indicator, BPM, FPS */
	if (comp->debug_overlay && prev_output) {
		/* Lazy-load debug effect */
		if (!comp->debug_effect) {
			char *path = obs_module_file("effects/common/debug_overlay.effect");
			if (path) {
				char *errors = NULL;
				comp->debug_effect = gs_effect_create_from_file(path, &errors);
				if (comp->debug_effect) {
					comp->debug_image      = gs_effect_get_param_by_name(comp->debug_effect, "image");
					comp->debug_resolution = gs_effect_get_param_by_name(comp->debug_effect, "resolution");
					comp->debug_bands      = gs_effect_get_param_by_name(comp->debug_effect, "bands");
					comp->debug_beat_phase = gs_effect_get_param_by_name(comp->debug_effect, "beat_phase");
					comp->debug_bpm        = gs_effect_get_param_by_name(comp->debug_effect, "bpm");
					comp->debug_time       = gs_effect_get_param_by_name(comp->debug_effect, "time");
					comp->debug_fps        = gs_effect_get_param_by_name(comp->debug_effect, "fps");
					comp->debug_onset      = gs_effect_get_param_by_name(comp->debug_effect, "onset_strength");
					blog(LOG_INFO, "[VJLink] Debug overlay effect loaded");
				} else {
					blog(LOG_ERROR, "[VJLink] Failed to load debug overlay: %s",
					     errors ? errors : "unknown");
				}
				bfree(errors);
				bfree(path);
			}
			if (!comp->debug_target)
				comp->debug_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		}

		if (comp->debug_effect && comp->debug_target) {
			struct vjlink_context *ctx = vjlink_get_context();

			/* FPS counter (real wall-clock time; the old fixed
			 * 1/60 s increment always reported exactly 60) */
			uint64_t now = os_gettime_ns();
			if (!comp->fps_window_start_ns)
				comp->fps_window_start_ns = now;
			comp->frame_count += 1.0f;
			double window_s = (double)(now - comp->fps_window_start_ns) / 1e9;
			if (window_s >= 1.0) {
				comp->current_fps = (float)(comp->frame_count / window_s);
				comp->frame_count = 0.0f;
				comp->fps_window_start_ns = now;
			}

			gs_texrender_reset(comp->debug_target);
			if (gs_texrender_begin(comp->debug_target, comp->width, comp->height)) {
				struct vec4 clear;
				vec4_zero(&clear);
				gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
				gs_ortho(0.0f, (float)comp->width, 0.0f,
				         (float)comp->height, -1.0f, 1.0f);
				gs_matrix_identity();

				gs_blend_state_push();
				gs_enable_blending(false);

				bind_internal_effect_defaults(comp->debug_effect, prev_output);
				gs_effect_set_texture(comp->debug_image, prev_output);
				if (comp->debug_resolution) {
					struct vec2 res;
					vec2_set(&res, (float)comp->width, (float)comp->height);
					gs_effect_set_vec2(comp->debug_resolution, &res);
				}
				if (comp->debug_bands) {
					struct vec4 b;
					vec4_set(&b, ctx->bands[0], ctx->bands[1],
					         ctx->bands[2], ctx->bands[3]);
					gs_effect_set_vec4(comp->debug_bands, &b);
				}
				if (comp->debug_beat_phase)
					gs_effect_set_float(comp->debug_beat_phase, ctx->beat_phase);
				if (comp->debug_bpm)
					gs_effect_set_float(comp->debug_bpm, ctx->bpm);
				if (comp->debug_time)
					gs_effect_set_float(comp->debug_time, ctx->elapsed_time);
				if (comp->debug_fps)
					gs_effect_set_float(comp->debug_fps, comp->current_fps);
				if (comp->debug_onset)
					gs_effect_set_float(comp->debug_onset, ctx->onset_strength);

				while (gs_effect_loop(comp->debug_effect, "Draw")) {
					gs_draw_sprite(prev_output, 0, comp->width, comp->height);
				}

				gs_blend_state_pop();
				gs_texrender_end(comp->debug_target);
				prev_output = gs_texrender_get_texture(comp->debug_target);
			}
		}
	}

	return prev_output;
}
