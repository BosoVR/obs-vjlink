#include "media_layer.h"
#include <obs-module.h>
#include <string.h>
#include <math.h>

void vjlink_media_layers_init(struct vjlink_media_layers *ml,
                               uint32_t width, uint32_t height)
{
	if (!ml)
		return;

	memset(ml, 0, sizeof(*ml));
	ml->width = width;
	ml->height = height;

	for (int i = 0; i < VJLINK_MAX_MEDIA_LAYERS; i++) {
		ml->layers[i].opacity = 1.0f;
		ml->layers[i].scale = 1.0f;
		ml->layers[i].pos_x = 0.5f;
		ml->layers[i].pos_y = 0.5f;
		ml->layers[i].blend_mode = VJLINK_BLEND_NORMAL;
		ml->layers[i].threshold = 0.3f;
		ml->layers[i].intensity = 1.0f;
	}

	ml->initialized = true;
	blog(LOG_INFO, "[VJLink] Media layers initialized");
}

void vjlink_media_layers_destroy(struct vjlink_media_layers *ml)
{
	if (!ml)
		return;

	for (int i = 0; i < VJLINK_MAX_MEDIA_LAYERS; i++) {
		if (ml->layers[i].loaded) {
			obs_enter_graphics();
			gs_image_file_free(&ml->layers[i].image);
			obs_leave_graphics();
			ml->layers[i].loaded = false;
		}
	}

	if (ml->composite_target) {
		obs_enter_graphics();
		gs_texrender_destroy(ml->composite_target);
		obs_leave_graphics();
		ml->composite_target = NULL;
	}

	if (ml->draw_effect) {
		obs_enter_graphics();
		gs_effect_destroy(ml->draw_effect);
		obs_leave_graphics();
		ml->draw_effect = NULL;
	}

	ml->initialized = false;
}

void vjlink_media_layer_set(struct vjlink_media_layers *ml, int index,
                             const char *path,
                             enum vjlink_media_trigger_mode trigger_mode,
                             int trigger_band, float threshold,
                             float intensity)
{
	if (!ml || index < 0 || index >= VJLINK_MAX_MEDIA_LAYERS)
		return;

	struct vjlink_media_layer *layer = &ml->layers[index];

	if (!path)
		path = "";

	/*
	 * Called from the WebSocket/HTTP threads. Decoding (a large GIF can
	 * take hundreds of ms) runs WITHOUT the graphics lock - holding it
	 * froze the whole OBS output meanwhile. Only the texture upload and
	 * the swap run inside the graphics context, which also serializes
	 * against the render thread reading layer->image every frame.
	 */
	bool changed = !layer->loaded || strcmp(layer->path, path) != 0;
	gs_image_file_t fresh;
	bool have_fresh = false;

	if (changed && path[0]) {
		memset(&fresh, 0, sizeof(fresh));
		gs_image_file_init(&fresh, path);
		have_fresh = fresh.loaded;
		if (!have_fresh) {
			gs_image_file_free(&fresh);
			blog(LOG_WARNING, "[VJLink] Failed to load media: %s", path);
		}
	}

	if (changed) {
		obs_enter_graphics();
		if (layer->loaded) {
			gs_image_file_free(&layer->image);
			layer->loaded = false;
		}
		if (have_fresh) {
			layer->image = fresh;
			gs_image_file_init_texture(&layer->image);
			layer->loaded = true;
			layer->enabled = true;
		}
		obs_leave_graphics();

		strncpy(layer->path, path, sizeof(layer->path) - 1);
		layer->path[sizeof(layer->path) - 1] = '\0';
		if (have_fresh)
			blog(LOG_INFO, "[VJLink] Media layer %d loaded: %s",
			     index, path);
	}

	layer->trigger_mode = trigger_mode;
	layer->trigger_band = (trigger_band >= 0 && trigger_band < VJLINK_NUM_BANDS)
		? trigger_band : 0;
	layer->threshold = fmaxf(0.0f, fminf(1.0f, threshold));
	layer->intensity = fmaxf(0.0f, fminf(2.0f, intensity));
}

void vjlink_media_layer_clear(struct vjlink_media_layers *ml, int index)
{
	if (!ml || index < 0 || index >= VJLINK_MAX_MEDIA_LAYERS)
		return;

	struct vjlink_media_layer *layer = &ml->layers[index];

	obs_enter_graphics();
	if (layer->loaded) {
		gs_image_file_free(&layer->image);
		layer->loaded = false;
	}
	obs_leave_graphics();

	layer->enabled = false;
	layer->path[0] = '\0';
}

static float compute_media_opacity(struct vjlink_media_layer *layer)
{
	struct vjlink_context *ctx = vjlink_get_context();
	float base = layer->opacity * layer->intensity;

	switch (layer->trigger_mode) {
	case VJLINK_MEDIA_ALWAYS_ON:
		return base;

	case VJLINK_MEDIA_BAND_TRIGGER: {
		float band_val = ctx->bands[layer->trigger_band];
		if (band_val > layer->threshold) {
			float range = 1.0f - layer->threshold;
			float activation = (range > 0.001f)
				? (band_val - layer->threshold) / range
				: 0.0f;
			return base * activation;
		}
		return 0.0f;
	}

	case VJLINK_MEDIA_BEAT_TRIGGER: {
		float envelope = 1.0f - ctx->beat_phase;
		envelope = envelope * envelope; /* quadratic decay */
		if (envelope > layer->threshold)
			return base * envelope;
		return 0.0f;
	}

	case VJLINK_MEDIA_GATE: {
		float band_val = ctx->bands[layer->trigger_band];
		if (band_val > layer->threshold)
			return base;
		return 0.0f;
	}

	default:
		return base;
	}
}

static gs_effect_t *get_draw_effect(struct vjlink_media_layers *ml)
{
	if (ml->draw_effect || ml->draw_effect_failed)
		return ml->draw_effect;

	char *path = obs_module_file("effects/common/vjlink_blend.effect");
	if (path) {
		char *errors = NULL;
		ml->draw_effect = gs_effect_create_from_file(path, &errors);
		if (!ml->draw_effect)
			blog(LOG_WARNING, "[VJLink] Media layer opacity effect "
			     "failed to load: %s", errors ? errors : "unknown");
		bfree(errors);
		bfree(path);
	}
	if (!ml->draw_effect)
		ml->draw_effect_failed = true;
	return ml->draw_effect;
}

static bool any_media_layer_loaded(const struct vjlink_media_layers *ml)
{
	for (int i = 0; i < VJLINK_MAX_MEDIA_LAYERS; i++) {
		if (ml->layers[i].enabled && ml->layers[i].loaded)
			return true;
	}
	return false;
}

static bool render_media_layers_internal(struct vjlink_media_layers *ml,
                                         uint32_t canvas_w,
                                         uint32_t canvas_h,
                                         uint64_t elapsed_ns)
{
	if (!ml || !ml->initialized)
		return false;

	bool drew_any = false;

	/* Images are sized in output pixels; the canvas may be the reduced
	 * internal render size (GPU quality), so scale accordingly. */
	float px_scale = ml->width ? (float)canvas_w / (float)ml->width : 1.0f;

	for (int i = 0; i < VJLINK_MAX_MEDIA_LAYERS; i++) {
		struct vjlink_media_layer *layer = &ml->layers[i];
		if (!layer->enabled || !layer->loaded)
			continue;

		/* Update GIF animation. gs_image_file_tick() takes elapsed
		 * nanoseconds; the former 0.016667f truncated to 0. */
		if (elapsed_ns && gs_image_file_tick(&layer->image, elapsed_ns))
			gs_image_file_update_texture(&layer->image);

		/* Compute audio-reactive opacity */
		layer->current_opacity = compute_media_opacity(layer);
		if (layer->current_opacity <= 0.001f)
			continue;

		gs_texture_t *tex = layer->image.texture;
		if (!tex)
			continue;

		drew_any = true;

		/* Calculate position and size. The sprite is drawn at native
		 * size and scaled once by the matrix below (it used to be
		 * scaled twice, i.e. by scale^2). */
		float tex_w = (float)gs_texture_get_width(tex);
		float tex_h = (float)gs_texture_get_height(tex);
		float draw_scale = layer->scale * px_scale;
		float img_w = tex_w * draw_scale;
		float img_h = tex_h * draw_scale;
		float x = layer->pos_x * (float)canvas_w - img_w * 0.5f;
		float y = layer->pos_y * (float)canvas_h - img_h * 0.5f;

		/* Set blend mode */
		gs_blend_state_push();
		gs_enable_blending(true);

		switch (layer->blend_mode) {
		case VJLINK_BLEND_ADD:
			gs_blend_function(GS_BLEND_ONE, GS_BLEND_ONE);
			break;
		case VJLINK_BLEND_MULTIPLY:
			gs_blend_function(GS_BLEND_DSTCOLOR, GS_BLEND_ZERO);
			break;
		case VJLINK_BLEND_SCREEN:
			gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCCOLOR);
			break;
		default:
			/* Separate alpha: plain SRCALPHA/INVSRCALPHA on the
			 * transparent composite squared the alpha (50% -> 25%) */
			gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA,
			                           GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
			break;
		}

		/* Draw the media layer with its audio-reactive opacity.
		 * Fallback (no blend effect): plain draw at full opacity. */
		gs_effect_t *effect = get_draw_effect(ml);
		const char *tech = "Opacity";
		if (effect) {
			gs_effect_set_texture(
				gs_effect_get_param_by_name(effect, "image"), tex);
			gs_effect_set_texture(
				gs_effect_get_param_by_name(effect, "base_tex"), tex);
			gs_effect_set_float(
				gs_effect_get_param_by_name(effect, "opacity"),
				fminf(layer->current_opacity, 1.0f));
			gs_effect_set_float(
				gs_effect_get_param_by_name(effect, "blend_mode"),
				(float)layer->blend_mode);
		} else {
			effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
			tech = "Draw";
			gs_effect_set_texture(
				gs_effect_get_param_by_name(effect, "image"), tex);
		}

		gs_matrix_push();
		gs_matrix_translate3f(x, y, 0.0f);
		gs_matrix_scale3f(draw_scale, draw_scale, 1.0f);

		while (gs_effect_loop(effect, tech)) {
			gs_draw_sprite(tex, 0, (uint32_t)tex_w, (uint32_t)tex_h);
		}

		gs_matrix_pop();
		gs_blend_state_pop();
	}

	return drew_any;
}

void vjlink_media_layers_render(struct vjlink_media_layers *ml,
                                 uint32_t canvas_w, uint32_t canvas_h,
                                 uint64_t elapsed_ns)
{
	render_media_layers_internal(ml, canvas_w, canvas_h, elapsed_ns);
}

gs_texture_t *vjlink_media_layers_render_texture(struct vjlink_media_layers *ml,
                                                 uint32_t canvas_w,
                                                 uint32_t canvas_h,
                                                 uint64_t elapsed_ns)
{
	if (!ml || !ml->initialized)
		return NULL;

	/* No media loaded: skip the full-resolution clear pass every frame */
	if (!any_media_layer_loaded(ml))
		return NULL;

	if (!ml->composite_target)
		ml->composite_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);

	if (!ml->composite_target)
		return NULL;

	gs_texrender_reset(ml->composite_target);
	if (!gs_texrender_begin(ml->composite_target, canvas_w, canvas_h))
		return NULL;

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);

	gs_ortho(0.0f, (float)canvas_w, 0.0f, (float)canvas_h,
	         -100.0f, 100.0f);
	gs_matrix_identity();

	bool drew_any = render_media_layers_internal(ml, canvas_w, canvas_h,
	                                             elapsed_ns);

	gs_texrender_end(ml->composite_target);

	return drew_any ? gs_texrender_get_texture(ml->composite_target) : NULL;
}
