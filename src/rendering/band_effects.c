#include "band_effects.h"
#include "effect_system.h"
#include "audio/audio_texture.h"
#include "rendering/strobe_limiter.h"
#include "rendering/band_fx_gate.h"
#include <obs-module.h>
#include <util/platform.h>
#include <string.h>
#include <math.h>

static void apply_band_blend_mode(enum vjlink_blend_mode mode)
{
	gs_blend_state_push();
	gs_enable_blending(true);

	switch (mode) {
	case VJLINK_BLEND_ADD:
		gs_blend_function(GS_BLEND_SRCALPHA, GS_BLEND_ONE);
		break;
	case VJLINK_BLEND_MULTIPLY:
		gs_blend_function(GS_BLEND_DSTCOLOR, GS_BLEND_ZERO);
		break;
	case VJLINK_BLEND_SCREEN:
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCCOLOR);
		break;
	case VJLINK_BLEND_NORMAL:
	default:
		gs_blend_function(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA);
		break;
	}
}

static bool is_continuous_visual_slot(const struct vjlink_band_slot *slot)
{
	if (!slot || !slot->effect_id[0])
		return false;

	return strcmp(slot->effect_id, "screen_ring") == 0 ||
	       strcmp(slot->effect_id, "logo_extrude_3d") == 0;
}

/* Continuous visuals (screen ring, 3D logo) render without a hit, but
 * still obey master / mute / solo, or a test fire */
static bool continuous_slot_visible(const struct vjlink_band_effects *bfx, int band)
{
	if (!is_continuous_visual_slot(&bfx->slots[band]))
		return false;
	struct vjlink_context *ctx = vjlink_get_context();
	return vjlink_band_fx_allowed(ctx->band_fx_master_on, ctx->band_fx_mute_mask,
	                              ctx->band_fx_solo, band) ||
	       os_gettime_ns() < ctx->band_fx_test_until_ns[band];
}

void vjlink_band_effects_init(struct vjlink_band_effects *bfx,
                               uint32_t width, uint32_t height)
{
	if (!bfx)
		return;

	memset(bfx, 0, sizeof(*bfx));
	bfx->width = width;
	bfx->height = height;

	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		bfx->slots[i].render_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		bfx->slots[i].threshold = 0.3f;
		bfx->slots[i].intensity = 1.0f;
		bfx->slots[i].attack = 0.65f;
		bfx->slots[i].release = 0.18f;
		bfx->slots[i].hold_frames = 6.0f;
		bfx->slots[i].blend_mode = VJLINK_BLEND_ADD;
		bfx->slots[i].blend_alpha = 1.0f;
		bfx->render_order[i] = i; /* default: bass(0) bottom -> treble(3) top */
	}

	bfx->composite_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	bfx->composite_target2 = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	bfx->initialized = true;
	blog(LOG_INFO, "[VJLink] Band effects initialized (%ux%u)", width, height);
}

void vjlink_band_effects_set_slot_response(struct vjlink_band_effects *bfx,
                                           int band, float attack,
                                           float release, float hold_frames)
{
	if (!bfx || band < 0 || band >= VJLINK_NUM_BANDS)
		return;

	struct vjlink_band_slot *slot = &bfx->slots[band];
	slot->attack = fmaxf(0.01f, fminf(1.0f, attack));
	slot->release = fmaxf(0.01f, fminf(1.0f, release));
	slot->hold_frames = fmaxf(0.0f, fminf(60.0f, hold_frames));
}

void vjlink_band_effects_set_order(struct vjlink_band_effects *bfx,
                                    const int order[VJLINK_NUM_BANDS])
{
	if (!bfx || !order)
		return;
	/* Validate: every band index 0..3 must appear exactly once */
	int seen[VJLINK_NUM_BANDS] = {0};
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		int v = order[i];
		if (v < 0 || v >= VJLINK_NUM_BANDS) return;
		if (seen[v]) return;
		seen[v] = 1;
	}
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		bfx->render_order[i] = order[i];
	}
}

void vjlink_band_effects_destroy(struct vjlink_band_effects *bfx)
{
	if (!bfx)
		return;

	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		if (bfx->slots[i].render_target) {
			gs_texrender_destroy(bfx->slots[i].render_target);
			bfx->slots[i].render_target = NULL;
		}
	}

	if (bfx->composite_target) {
		gs_texrender_destroy(bfx->composite_target);
		bfx->composite_target = NULL;
	}
	if (bfx->composite_target2) {
		gs_texrender_destroy(bfx->composite_target2);
		bfx->composite_target2 = NULL;
	}
	if (bfx->opacity_effect) {
		gs_effect_destroy(bfx->opacity_effect);
		bfx->opacity_effect = NULL;
	}
	bfx->opacity_failed = false;

	bfx->initialized = false;
}

void vjlink_band_effects_resize(struct vjlink_band_effects *bfx,
                                 uint32_t width, uint32_t height)
{
	if (!bfx)
		return;

	bfx->width = width;
	bfx->height = height;

	/* Recreate render targets */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		if (bfx->slots[i].render_target)
			gs_texrender_destroy(bfx->slots[i].render_target);
		bfx->slots[i].render_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	}

	if (bfx->composite_target)
		gs_texrender_destroy(bfx->composite_target);
	bfx->composite_target = gs_texrender_create(GS_RGBA, GS_ZS_NONE);

	if (bfx->composite_target2)
		gs_texrender_destroy(bfx->composite_target2);
	bfx->composite_target2 = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
}

void vjlink_band_effects_set_slot(struct vjlink_band_effects *bfx,
                                   int band, const char *effect_id,
                                   float threshold, float intensity)
{
	if (!bfx || band < 0 || band >= VJLINK_NUM_BANDS)
		return;

	struct vjlink_band_slot *slot = &bfx->slots[band];

	if (!effect_id || !effect_id[0]) {
		vjlink_band_effects_clear_slot(bfx, band);
		return;
	}

	/* Only reinit params when effect actually changes */
	bool effect_changed = (strcmp(slot->effect_id, effect_id) != 0);

	slot->threshold = fmaxf(0.0f, fminf(1.0f, threshold));
	slot->intensity = fmaxf(0.0f, fminf(2.0f, intensity));

	if (effect_changed) {
		strncpy(slot->effect_id, effect_id, sizeof(slot->effect_id) - 1);
		slot->entry = vjlink_effect_system_find(effect_id);
		slot->enabled = (slot->entry != NULL);

		if (slot->enabled) {
			/* Initialize param values from metadata defaults */
			for (uint32_t i = 0; i < slot->entry->param_count; i++) {
				for (int c = 0; c < 4; c++) {
					slot->requested_param_values[i][c] =
						slot->entry->params[i].default_val[c];
					slot->param_values[i][c] =
						slot->requested_param_values[i][c];
				}
				slot->param_values[i][0] = vjlink_strobe_limit_rate(
					slot->entry->params[i].name,
					slot->requested_param_values[i][0]);
			}
		}
	}

	/* Log only real changes: the UI resends the slot on every slider
	 * step, which used to flood the OBS log. */
	if (!effect_changed) {
		/* nothing */
	} else if (slot->enabled) {
		blog(LOG_INFO,
		     "[VJLink] Band %d: effect='%s', threshold=%.2f, intensity=%.2f",
		     band, effect_id, threshold, intensity);
	} else {
		blog(LOG_WARNING,
		     "[VJLink] Band %d: effect '%s' not found", band, effect_id);
	}
}

void vjlink_band_effects_apply_strobe_rate_limit(struct vjlink_band_effects *bfx)
{
	if (!bfx)
		return;
	for (int band = 0; band < VJLINK_NUM_BANDS; band++) {
		struct vjlink_band_slot *slot = &bfx->slots[band];
		if (!slot->entry)
			continue;
		for (uint32_t i = 0; i < slot->entry->param_count; i++) {
			vjlink_strobe_reapply_requested(
				vjlink_get_context()->strobe_rate_limit_hz,
				slot->entry->params[i].name,
				slot->requested_param_values[i][0],
				&slot->param_values[i][0]);
		}
	}
}

void vjlink_band_effects_clear_slot(struct vjlink_band_effects *bfx, int band)
{
	if (!bfx || band < 0 || band >= VJLINK_NUM_BANDS)
		return;

	struct vjlink_band_slot *slot = &bfx->slots[band];
	slot->effect_id[0] = '\0';
	slot->entry = NULL;
	slot->enabled = false;
	slot->current_activation = 0.0f;
}

void vjlink_band_effects_update(struct vjlink_band_effects *bfx)
{
	if (!bfx)
		return;

	struct vjlink_context *ctx = vjlink_get_context();

	/* Attack/release/hold are specified per 60 fps frame (UI "f" units).
	 * Scale them by the real frame time so a flash behaves the same at
	 * 30, 60 or 144 fps (it used to be twice as slow at 30 fps). */
	uint64_t now = os_gettime_ns();
	float dt = bfx->last_update_ns
		? (float)((double)(now - bfx->last_update_ns) / 1e9) : 1.0f / 60.0f;
	bfx->last_update_ns = now;
	if (dt <= 0.0f || dt > 0.25f)
		dt = 1.0f / 60.0f;
	float frames = dt * 60.0f;

	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		struct vjlink_band_slot *slot = &bfx->slots[i];
		if (!slot->enabled) {
			slot->current_activation = 0.0f;
			slot->target_activation = 0.0f;
			slot->hold_remaining = 0.0f;
			continue;
		}

		float band_val = ctx->bands[i];
		float activation = 0.0f;

		if (band_val > slot->threshold) {
			float range = 1.0f - slot->threshold;
			if (range > 0.001f)
				activation = (band_val - slot->threshold) / range;
			activation *= slot->intensity;
			if (activation > 1.0f)
				activation = 1.0f;
		}

		/* Master / mute / solo gate the music; a test fire overrides */
		bool allowed = vjlink_band_fx_allowed(ctx->band_fx_master_on,
		                                      ctx->band_fx_mute_mask,
		                                      ctx->band_fx_solo, i);
		bool testing = now < ctx->band_fx_test_until_ns[i];
		activation = vjlink_band_fx_target(activation, allowed, testing,
		                                   slot->intensity);

		slot->target_activation = activation;
		if (activation > 0.001f) {
			slot->hold_remaining = slot->hold_frames;
		} else if (slot->hold_remaining > 0.0f) {
			slot->hold_remaining -= frames;
			activation = slot->current_activation;
		}

		float rate = (activation > slot->current_activation)
			? slot->attack : slot->release;
		if (rate > 0.999f)
			rate = 0.999f;
		rate = 1.0f - powf(1.0f - rate, frames);
		slot->current_activation +=
			(activation - slot->current_activation) * rate;
		if (slot->current_activation < 0.001f)
			slot->current_activation = 0.0f;
	}

	/* Log band activations every ~5 seconds at 60fps (300 frames) */
	{
		if ((bfx->log_counter++ % 300) == 0) {
			for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
				struct vjlink_band_slot *s = &bfx->slots[i];
				if (s->enabled) {
					blog(LOG_DEBUG,
					     "[VJLink] Band %d: val=%.3f "
					     "thresh=%.3f activation=%.3f "
					     "effect='%s'",
					     i, ctx->bands[i],
					     s->threshold,
					     s->current_activation,
					     s->effect_id);
				}
			}
		}
	}
}

static bool ensure_opacity_effect(struct vjlink_band_effects *bfx)
{
	if (bfx->opacity_effect)
		return true;
	if (bfx->opacity_failed)
		return false;
	char *path = obs_module_file("effects/common/vjlink_blend.effect");
	if (path) {
		char *errors = NULL;
		bfx->opacity_effect = gs_effect_create_from_file(path, &errors);
		if (!bfx->opacity_effect)
			blog(LOG_ERROR, "[VJLink] Band FX: failed to load vjlink_blend: %s",
			     errors ? errors : "unknown");
		bfree(errors);
		bfree(path);
	}
	if (!bfx->opacity_effect) {
		bfx->opacity_failed = true;
		return false;
	}
	bfx->opacity_image = gs_effect_get_param_by_name(bfx->opacity_effect, "image");
	bfx->opacity_value = gs_effect_get_param_by_name(bfx->opacity_effect, "opacity");
	bfx->opacity_mode = gs_effect_get_param_by_name(bfx->opacity_effect, "blend_mode");
	return true;
}

static void render_band_slot(struct vjlink_band_effects *bfx,
                              struct vjlink_band_slot *slot,
                              gs_texture_t *input_tex)
{
	bool continuous_visual = is_continuous_visual_slot(slot);
	if (!slot->entry || !slot->enabled ||
	    (!continuous_visual && slot->current_activation < VJLINK_BAND_FX_VISIBLE))
		return;

	if (!vjlink_effect_ensure_loaded(slot->entry))
		return;

	gs_texrender_reset(slot->render_target);
	if (!gs_texrender_begin(slot->render_target, bfx->width, bfx->height))
		return;

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);

	gs_ortho(0.0f, (float)bfx->width, 0.0f, (float)bfx->height,
	         -100.0f, 100.0f);
	gs_matrix_identity();

	/* Force opaque writes */
	gs_blend_state_push();
	gs_reset_blend_state();
	gs_enable_blending(false);
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	/* Bind standard uniforms (NULL input_tex is handled by
	 * bind_uniforms which sets fallback texture for unbound params) */
	vjlink_effect_bind_uniforms(slot->entry, input_tex, NULL,
	                            bfx->width, bfx->height);

	if (slot->entry->p_has_input)
		gs_effect_set_float(slot->entry->p_has_input,
		                    input_tex ? 1.0f : 0.0f);

	/* Bind band_activation uniform */
	if (slot->entry->p_band_activation)
		gs_effect_set_float(slot->entry->p_band_activation,
		                    (continuous_visual
		                     ? fmaxf(slot->current_activation, 0.85f)
		                     : slot->current_activation) *
		                    slot->blend_alpha);

	/* Bind custom parameter values (from band slot or defaults) */
	vjlink_effect_bind_custom_params(slot->entry,
		(const float (*)[4])slot->param_values);

	/* Draw full-screen quad */
	while (gs_effect_loop(slot->entry->effect, "Draw")) {
		gs_draw_sprite(NULL, 0, bfx->width, bfx->height);
	}

	gs_blend_state_pop();

	gs_texrender_end(slot->render_target);
}

gs_texture_t *vjlink_band_effects_render(struct vjlink_band_effects *bfx,
                                          gs_texture_t *input_tex)
{
	if (!bfx || !bfx->initialized)
		return input_tex;

	/* Update activation values */
	vjlink_band_effects_update(bfx);

	/* Check if any band has activation > 0 */
	bool any_active = false;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		if (bfx->slots[i].enabled &&
		    (bfx->slots[i].current_activation >= VJLINK_BAND_FX_VISIBLE ||
		     continuous_slot_visible(bfx, i))) {
			any_active = true;
			break;
		}
	}

	if (!any_active)
		return input_tex;

	/* Render every active band effect into its own target first, in
	 * the user-defined Z order. */
	int active[VJLINK_NUM_BANDS];
	int active_count = 0;
	for (int oi = 0; oi < VJLINK_NUM_BANDS; oi++) {
		int i = bfx->render_order[oi];
		if (i < 0 || i >= VJLINK_NUM_BANDS) i = oi; /* defensive */
		struct vjlink_band_slot *slot = &bfx->slots[i];
		if (!slot->enabled ||
		    (!continuous_slot_visible(bfx, i) &&
		     slot->current_activation < VJLINK_BAND_FX_VISIBLE))
			continue;
		render_band_slot(bfx, slot, input_tex);
		active[active_count++] = i;
	}
	if (active_count == 0)
		return input_tex;

	/* Then ONE composite pass: base + every band blended on top.
	 * The old ping-pong copied the whole composite again per band with
	 * OBS' default SRCALPHA blend, which multiplied RGB by alpha on every
	 * copy (transparent output got darker with each active band) and
	 * cost an extra full-screen pass per band. If input_tex is NULL
	 * (transparent_bg mode) the base stays transparent so only the
	 * flash overlays show. */
	gs_effect_t *default_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *img = gs_effect_get_param_by_name(default_effect, "image");

	gs_texrender_reset(bfx->composite_target);
	if (!gs_texrender_begin(bfx->composite_target, bfx->width, bfx->height))
		return input_tex;

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
	gs_ortho(0.0f, (float)bfx->width, 0.0f, (float)bfx->height,
	         -1.0f, 1.0f);
	gs_matrix_identity();

	if (input_tex) {
		gs_blend_state_push();
		gs_enable_blending(false);
		gs_effect_set_texture(img, input_tex);
		while (gs_effect_loop(default_effect, "Draw")) {
			gs_draw_sprite(input_tex, 0, bfx->width, bfx->height);
		}
		gs_blend_state_pop();
	}

	bool have_opacity = ensure_opacity_effect(bfx);
	for (int k = 0; k < active_count; k++) {
		struct vjlink_band_slot *slot = &bfx->slots[active[k]];
		gs_texture_t *band_tex =
			gs_texrender_get_texture(slot->render_target);
		if (!band_tex)
			continue;

		/* Blend band effect on top with activation-scaled opacity, so
		 * it fades with its trigger (it used to be drawn at full
		 * strength through the whole release tail) */
		float opacity = vjlink_band_fx_opacity(slot->current_activation,
			is_continuous_visual_slot(slot)) * slot->blend_alpha;
		apply_band_blend_mode(slot->blend_mode);
		if (have_opacity) {
			/* Normal and Add take straight alpha; Multiply and
			 * Screen need the shader's own encoding */
			float mode = slot->blend_mode == VJLINK_BLEND_ADD
				? 0.0f : (float)slot->blend_mode;
			gs_effect_set_texture(bfx->opacity_image, band_tex);
			gs_effect_set_float(bfx->opacity_value, opacity);
			gs_effect_set_float(bfx->opacity_mode, mode);
			while (gs_effect_loop(bfx->opacity_effect, "Opacity"))
				gs_draw_sprite(band_tex, 0, bfx->width, bfx->height);
		} else {
			gs_effect_set_texture(img, band_tex);
			while (gs_effect_loop(default_effect, "Draw"))
				gs_draw_sprite(band_tex, 0, bfx->width, bfx->height);
		}
		gs_blend_state_pop();
	}

	gs_texrender_end(bfx->composite_target);
	return gs_texrender_get_texture(bfx->composite_target);
}
