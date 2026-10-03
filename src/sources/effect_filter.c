#include "effect_filter.h"
#include "vjlink_context.h"
#include "rendering/effect_system.h"
#include "audio/audio_texture.h"
#include "ui/properties_builder.h"
#include <obs-module.h>
#include <stdio.h>

/*
 * VJLink Effect Filter
 *
 * Applied to any video source. Runs a VJLink shader effect
 * using the source texture as input and the audio texture as a uniform.
 *
 * Rendering pipeline (matches obs-shaderfilter pattern):
 *
 *   Phase 1 - Capture source:
 *     process_filter_begin(OBS_NO_DIRECT_RENDERING)
 *     texrender_begin(input_texrender)
 *       process_filter_end(pass_through)  → source drawn into our texrender
 *     texrender_end(input_texrender)
 *
 *   Phase 2 - Apply VJLink effect:
 *     texrender_begin(output_texrender)
 *       bind_uniforms(source_tex, ...)    → sets image + input_tex + audio
 *       gs_effect_loop(vjlink_effect)     → draws into output texrender
 *     texrender_end(output_texrender)
 *
 *   Phase 3 - Output to OBS:
 *     draw output_tex with the default effect (sRGB-aware, like
 *     libobs' render_filter_tex). A second process_filter_begin/end
 *     pair must NOT be used here: process_filter_end binds its own
 *     freshly re-rendered source texture to "image", which overwrote
 *     the effect output (the filter showed the unprocessed source and
 *     rendered the source twice per frame).
 */

struct vjlink_effect_filter_data {
	obs_source_t               *source;
	char                        effect_id[64];
	struct vjlink_effect_entry *entry;
	bool                        needs_update;
	gs_texrender_t             *input_texrender;  /* captured source */
	gs_texrender_t             *output_texrender; /* effect output */
	gs_texrender_t             *prev_texrender;   /* previous captured source */
	gs_eparam_t                *cached_passthrough_image; /* cached "image" param */

	/* Transparent background: dark areas become see-through */
	bool                        transparent_bg;

	/* Custom parameter values read from OBS settings */
	float                       param_values[VJLINK_MAX_PARAMS][4];
};

static const char *vjlink_effect_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("VJLinkEffectFilter");
}

static void *vjlink_effect_filter_create(obs_data_t *settings, obs_source_t *source)
{
	struct vjlink_effect_filter_data *filter = calloc(1, sizeof(*filter));
	if (!filter)
		return NULL;

	filter->source = source;

	const char *effect = obs_data_get_string(settings, "effect");
	if (effect && *effect)
		strncpy(filter->effect_id, effect, sizeof(filter->effect_id) - 1);

	filter->needs_update = true;

	/* Ensure effect system is initialized */
	vjlink_effect_system_init();

	blog(LOG_INFO, "[VJLink] Effect filter created");
	return filter;
}

static void vjlink_effect_filter_destroy(void *data)
{
	struct vjlink_effect_filter_data *filter = data;
	if (!filter)
		return;

	obs_enter_graphics();
	if (filter->input_texrender)
		gs_texrender_destroy(filter->input_texrender);
	if (filter->output_texrender)
		gs_texrender_destroy(filter->output_texrender);
	if (filter->prev_texrender)
		gs_texrender_destroy(filter->prev_texrender);
	obs_leave_graphics();

	free(filter);
}

static void read_custom_params(struct vjlink_effect_filter_data *filter,
                               obs_data_t *settings)
{
	/* Only user-set values are read; metadata defaults stay otherwise */
	vjlink_props_read_effect_params(settings, filter->entry,
	                                filter->param_values);
}

static void vjlink_effect_filter_update(void *data, obs_data_t *settings)
{
	struct vjlink_effect_filter_data *filter = data;

	const char *effect = obs_data_get_string(settings, "effect");
	if (effect && strcmp(effect, filter->effect_id) != 0) {
		strncpy(filter->effect_id, effect, sizeof(filter->effect_id) - 1);
		filter->needs_update = true;
	}

	/* Read custom parameter values from UI sliders (effect changes are
	 * read on the render thread after the new entry is resolved) */
	if (!filter->needs_update)
		read_custom_params(filter, settings);

	/* Transparent background toggle */
	filter->transparent_bg = obs_data_get_bool(settings, "transparent_bg");
}

static obs_properties_t *vjlink_effect_filter_properties(void *data)
{
	struct vjlink_effect_filter_data *filter = data;

	obs_properties_t *props = obs_properties_create();

	/* Transparent background toggle */
	obs_properties_add_bool(props, "transparent_bg",
		"Transparent Background");

	/* Categorized effect dropdown */
	vjlink_props_add_effect_list(props, "effect",
		obs_module_text("VJLinkEffectFilter.Effect"));
	obs_property_set_modified_callback(obs_properties_get(props, "effect"),
		vjlink_props_effect_modified);

	/* Dynamic effect parameters */
	if (filter && filter->effect_id[0])
		vjlink_props_add_effect_params(props, filter->effect_id);

	return props;
}

static void vjlink_effect_filter_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "effect", "");
	obs_data_set_default_bool(settings, "transparent_bg", true);

	/* Defaults for all effect params (per-effect keys) */
	vjlink_props_set_effect_param_defaults(settings);
}

/* Create or reset a texrender (never allocate per-frame) */
static gs_texrender_t *create_or_reset(gs_texrender_t *tr)
{
	if (!tr)
		tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	else
		gs_texrender_reset(tr);
	return tr;
}

static void copy_texture_to_texrender(gs_texrender_t **target,
                                      gs_texture_t *source,
                                      uint32_t width,
                                      uint32_t height)
{
	if (!source)
		return;

	*target = create_or_reset(*target);
	if (!*target)
		return;

	if (!gs_texrender_begin(*target, width, height))
		return;

	struct vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);

	gs_ortho(0.0f, (float)width, 0.0f, (float)height,
	         -100.0f, 100.0f);
	gs_matrix_identity();

	gs_blend_state_push();
	gs_reset_blend_state();
	gs_enable_blending(false);
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
	gs_effect_set_texture(image, source);
	while (gs_effect_loop(effect, "Draw")) {
		gs_draw_sprite(source, 0, width, height);
	}

	gs_blend_state_pop();
	gs_texrender_end(*target);
}

static void vjlink_effect_filter_video_render(void *data, gs_effect_t *obs_effect)
{
	UNUSED_PARAMETER(obs_effect);
	struct vjlink_effect_filter_data *filter = data;
	struct vjlink_context *ctx = vjlink_get_context();
	if (!ctx)
		return;

	/* Resolve effect entry if needed */
	if (filter->needs_update) {
		filter->needs_update = false;
		filter->cached_passthrough_image = NULL;
		if (filter->effect_id[0]) {
			filter->entry = vjlink_effect_system_find(filter->effect_id);
			if (filter->entry) {
				vjlink_effect_ensure_loaded(filter->entry);
				/* Initialize param values to defaults */
				for (uint32_t i = 0; i < filter->entry->param_count; i++)
					memcpy(filter->param_values[i],
					       filter->entry->params[i].default_val,
					       sizeof(float) * 4);
				/* Then read current settings */
				obs_data_t *s = obs_source_get_settings(filter->source);
				if (s) {
					read_custom_params(filter, s);
					obs_data_release(s);
				}
			}
		} else {
			filter->entry = NULL;
		}
	}

	/* If no effect selected, pass through */
	if (!filter->entry || !filter->entry->effect) {
		obs_source_skip_video_filter(filter->source);
		return;
	}

	/* Get source dimensions */
	obs_source_t *target = obs_filter_get_target(filter->source);
	uint32_t width = obs_source_get_base_width(target);
	uint32_t height = obs_source_get_base_height(target);

	if (width == 0 || height == 0) {
		obs_source_skip_video_filter(filter->source);
		return;
	}

	/* Ensure audio texture is uploaded */
	if (!ctx->audio_texture_created)
		vjlink_audio_texture_create();
	vjlink_audio_texture_upload();

	/*
	 * ===== Phase 1: Capture source into input_texrender =====
	 * obs_source_process_filter_begin captures the source.
	 * OBS_NO_DIRECT_RENDERING forces a texrender internally,
	 * guaranteeing "image" gets properly bound.
	 */
	if (!obs_source_process_filter_begin(filter->source, GS_RGBA,
	                                     OBS_NO_DIRECT_RENDERING)) {
		return;
	}

	filter->input_texrender = create_or_reset(filter->input_texrender);

	if (gs_texrender_begin(filter->input_texrender, width, height)) {
		gs_blend_state_push();
		gs_reset_blend_state();
		gs_enable_blending(false);
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

		gs_ortho(0.0f, (float)width, 0.0f, (float)height,
		         -100.0f, 100.0f);

		/* Draw source into our texrender via pass-through */
		obs_source_process_filter_end(filter->source,
			obs_get_base_effect(OBS_EFFECT_DEFAULT),
			width, height);

		gs_blend_state_pop();
		gs_texrender_end(filter->input_texrender);
	} else {
		/* texrender failed - fall back to simple pass-through */
		obs_source_process_filter_end(filter->source,
			obs_get_base_effect(OBS_EFFECT_DEFAULT),
			width, height);
		return;
	}

	gs_texture_t *source_tex =
		gs_texrender_get_texture(filter->input_texrender);
	if (!source_tex)
		return;

	gs_texture_t *prev_source_tex = filter->prev_texrender
		? gs_texrender_get_texture(filter->prev_texrender)
		: NULL;

	/*
	 * ===== Phase 2: Apply VJLink effect into output_texrender =====
	 */
	filter->output_texrender = create_or_reset(filter->output_texrender);

	if (!gs_texrender_begin(filter->output_texrender, width, height))
		return;

	{
		struct vec4 clear;
		float clear_alpha = filter->transparent_bg ? 0.0f : 1.0f;
		vec4_set(&clear, 0.0f, 0.0f, 0.0f, clear_alpha);
		gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);

		gs_ortho(0.0f, (float)width, 0.0f, (float)height,
		         -100.0f, 100.0f);

		gs_blend_state_push();
		gs_reset_blend_state();
		gs_enable_blending(false);
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

		/* Bind source_tex to BOTH "image" and "input_tex" */
		vjlink_effect_bind_uniforms(filter->entry, source_tex,
		                             prev_source_tex,
		                             width, height);
		vjlink_effect_bind_custom_params(filter->entry,
			(const float (*)[4])filter->param_values);

		/* Tell dual-mode shaders we have real input (filter mode) */
		if (filter->entry->p_has_input)
			gs_effect_set_float(filter->entry->p_has_input, 1.0f);

		/* Flash/strobe effects as filters: drive band_activation from
		 * the loudest band like in the compositor chain (it was always
		 * 0 here, so they never flashed) */
		if (filter->entry->p_band_activation) {
			float act = ctx->bands[0];
			for (int b = 1; b < VJLINK_NUM_BANDS; b++)
				if (ctx->bands[b] > act)
					act = ctx->bands[b];
			gs_effect_set_float(filter->entry->p_band_activation, act);
		}

		while (gs_effect_loop(filter->entry->effect, "Draw")) {
			gs_draw_sprite(source_tex, 0, width, height);
		}

		gs_blend_state_pop();
	}

	gs_texrender_end(filter->output_texrender);

	/* Store the current source for next frame's prev_tex - only for
	 * effects that read prev_tex (it was a full-res copy per frame for
	 * every filter) */
	if (filter->entry->p_prev_tex)
		copy_texture_to_texrender(&filter->prev_texrender, source_tex,
		                          width, height);

	gs_texture_t *output_tex =
		gs_texrender_get_texture(filter->output_texrender);
	if (!output_tex)
		return;

	/*
	 * ===== Phase 3: Output to OBS pipeline =====
	 * Draw the effect result into the current target. Phase 1 captured
	 * the source through the linear-sRGB path (this filter has
	 * OBS_SOURCE_SRGB), so read it back the same way.
	 */
	gs_effect_t *pass_through = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (!filter->cached_passthrough_image)
		filter->cached_passthrough_image =
			gs_effect_get_param_by_name(pass_through, "image");
	if (!filter->cached_passthrough_image)
		return;

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_effect_set_texture_srgb(filter->cached_passthrough_image, output_tex);

	/* Many shaders write alpha = max(r,g,b). With OBS' default
	 * SRCALPHA blend the dark areas were always see-through, so the
	 * "Transparent Background" checkbox had no effect when turned off. */
	gs_blend_state_push();
	if (!filter->transparent_bg) {
		gs_enable_blending(false);
	}

	while (gs_effect_loop(pass_through, "Draw")) {
		gs_draw_sprite(output_tex, 0, width, height);
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

struct obs_source_info vjlink_effect_filter_info = {
	.id             = "vjlink_effect_filter",
	.type           = OBS_SOURCE_TYPE_FILTER,
	.output_flags   = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name       = vjlink_effect_filter_name,
	.create         = vjlink_effect_filter_create,
	.destroy        = vjlink_effect_filter_destroy,
	.update         = vjlink_effect_filter_update,
	.get_properties = vjlink_effect_filter_properties,
	.get_defaults   = vjlink_effect_filter_defaults,
	.video_render   = vjlink_effect_filter_video_render,
};
