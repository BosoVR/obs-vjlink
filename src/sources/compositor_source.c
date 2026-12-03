#include "compositor_source.h"
#include "vjlink_context.h"
#include "rendering/compositor.h"
#include "rendering/effect_system.h"
#include "rendering/media_layer.h"
#include "rendering/obs_image.h"
#include "controls/osc_sender.h"
#include "controls/source_trigger.h"
#include "audio/audio_texture.h"
#include "ui/properties_builder.h"
#include "controls/hotkey_manager.h"
#include "presets/preset_manager.h"
#include "presets/param_animator.h"
#include "state/vjlink_state.h"
#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/platform.h>
#include <util/threading.h>
#include <stdio.h>

/*
 * VJLink Compositor Source (Phase 2)
 *
 * The main visual canvas. Uses the compositor renderer with full
 * effect chain support, feedback buffers, and blend modes.
 *
 * Properties:
 *   - width/height: output resolution
 *   - effect: currently selected effect from registry
 */

static const char *band_names[] = {"Bass", "Low-Mid", "High-Mid", "Treble"};
static const char *band_keys[]  = {"bass", "lowmid", "highmid", "treble"};

struct vjlink_compositor_data {
	obs_source_t              *source;
	uint32_t                   width;
	uint32_t                   height;
	struct vjlink_compositor  *renderer;
	char                       active_effect[64];
	bool                       needs_effect_update;
	bool                       needs_band_update;
	uint32_t                   startup_source_update_frames;

	/* Logo images (up to 3) */
	char                       logo_path[512];
	char                       logo_path2[512];
	char                       logo_path3[512];
	char                       logo_mesh_path[512];
	vjlink_image_t            logo_image;
	vjlink_image_t            logo_image2;
	vjlink_image_t            logo_image3;
	bool                       logo_loaded;
	bool                       logo_loaded2;
	bool                       logo_loaded3;
	bool                       logo_needs_load;
	bool                       logo_needs_load2;
	bool                       logo_needs_load3;

	/* Logo decoding runs on a worker thread (decoding a big PNG/GIF on
	 * the graphics thread stalled the whole OBS output) */
	pthread_t                  logo_worker;
	bool                       logo_worker_busy;     /* result pending */
	bool                       logo_worker_threaded; /* needs a join */
	volatile bool              logo_worker_done;
	int                        logo_worker_slot;
	char                       logo_worker_path[512];
	vjlink_image_t            logo_worker_img;

	/* Media layers and source triggers */
	struct vjlink_media_layers    media_layers;
	struct vjlink_source_triggers source_triggers;

	/* Resize requested from update() (UI thread); applied on the
	 * graphics thread because it recreates GPU render targets. */
	bool                       needs_resize;

	/* Animated GIF time accumulated in video_tick, consumed in render */
	uint64_t                   pending_anim_ns;

	/* Render the chain once per OBS frame. video_render runs once per
	 * view (preview, program, projectors); re-rendering for each view
	 * multiplied GPU cost and advanced feedback/band envelopes faster. */
	bool                       frame_dirty;
	bool                       has_cached_output;
	gs_texture_t              *cached_output;

	/* render_fps measurement */
	uint64_t                   fps_window_start_ns;
	uint32_t                   fps_window_frames;

	/* Last "preset" dropdown value seen in update() */
	char                       preset_setting[64];

	/* Band slot values last applied from the OBS settings. Only bands
	 * whose OBS settings changed are re-applied, so editing any other
	 * property no longer overwrites band effects set from the Web UI. */
	char                       band_applied_effect[VJLINK_NUM_BANDS][64];
	float                      band_applied_threshold[VJLINK_NUM_BANDS];
	float                      band_applied_intensity[VJLINK_NUM_BANDS];
	bool                       band_applied_valid[VJLINK_NUM_BANDS];
};

static void reapply_source_settings_on_ui(void *data)
{
	obs_source_t *source = data;
	obs_data_t *settings = obs_source_get_settings(source);
	if (settings) {
		/* Use the same OBS host update path as SetInputSettings. A direct
		 * call to our update callback during the first render was too early
		 * and left the restored Halo invisible until a later host update. */
		obs_source_update(source, settings);
		obs_data_release(settings);
		blog(LOG_INFO, "[VJLink] Reapplied startup source settings through OBS");
	}
	obs_source_release(source);
}

static const char *vjlink_compositor_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("VJLinkCompositor");
}

static void *vjlink_compositor_create(obs_data_t *settings, obs_source_t *source)
{
	struct vjlink_compositor_data *comp = calloc(1, sizeof(*comp));
	if (!comp)
		return NULL;

	comp->source = source;
	comp->width = (uint32_t)obs_data_get_int(settings, "width");
	comp->height = (uint32_t)obs_data_get_int(settings, "height");

	if (comp->width == 0) comp->width = 1920;
	if (comp->height == 0) comp->height = 1080;

	/* Nothing runs on OBS start until an effect is chosen in the Web UI.
	 * The last effect id is still written to the settings while working,
	 * so clear it here (scene load / OBS start); later update() calls and
	 * the startup settings replay then see no effect. Per-effect values
	 * (_vjlink_values_*) are kept and return when the effect is chosen.
	 * "Restore last effect on OBS start" opts back into the old behavior. */
	struct vjlink_context *ctx = vjlink_get_context();
	const bool restore_effect =
		obs_data_get_bool(settings, "restore_effect_on_start");
	const char *effect = obs_data_get_string(settings, "effect");
	if (effect && *effect) {
		if (restore_effect) {
			strncpy(comp->active_effect, effect,
			        sizeof(comp->active_effect) - 1);
		} else {
			blog(LOG_INFO, "[VJLink] Startup: not restoring saved effect '%s'",
			     effect);
			obs_data_set_string(settings, "effect", "");
		}
	}

	/* The saved live state (vjlink_state) queues its effect chain, main
	 * params and band slots at module load. Drop them too, otherwise the
	 * last effect still starts on its own after OBS launches. */
	if (!restore_effect) {
		pthread_mutex_lock(&ctx->mutex);
		if (ctx->pending_chain_replace && ctx->pending_chain_count > 0)
			blog(LOG_INFO, "[VJLink] Startup: not restoring saved chain "
			     "('%s', %d layer(s))", ctx->pending_chain[0].effect_id,
			     ctx->pending_chain_count);
		ctx->pending_chain_replace = false;
		ctx->pending_chain_count = 0;
		ctx->pending_param_count = 0;
		ctx->restore_bands_pending = false;
		pthread_mutex_unlock(&ctx->mutex);
	}

	/* Update global context */
	ctx->compositor_width = comp->width;
	ctx->compositor_height = comp->height;
	const char *logo_mesh = obs_data_get_string(settings, "logo_mesh_path");
	if (logo_mesh && *logo_mesh) {
		strncpy(comp->logo_mesh_path, logo_mesh,
		        sizeof(comp->logo_mesh_path) - 1);
		strncpy(ctx->pending_logo_mesh_path, comp->logo_mesh_path,
		        sizeof(ctx->pending_logo_mesh_path) - 1);
		ctx->logo_mesh_pending = true;
	}

	comp->needs_effect_update = true;

	/* Initialize media layers and source triggers */
	vjlink_media_layers_init(&comp->media_layers, comp->width, comp->height);
	vjlink_source_triggers_init(&comp->source_triggers);

	/* Weak ref for video wall sources */
	if (ctx->compositor_weak)
		obs_weak_source_release(ctx->compositor_weak);
	ctx->compositor_weak = obs_source_get_weak_source(source);

	/* Set context pointers for WebSocket access */
	ctx->active_media_layers = &comp->media_layers;
	ctx->active_source_triggers = &comp->source_triggers;

	blog(LOG_INFO, "[VJLink] Compositor source created (%ux%u)", comp->width, comp->height);
	return comp;
}

static void vjlink_compositor_destroy(void *data)
{
	struct vjlink_compositor_data *comp = data;
	if (!comp)
		return;

	/* Clear context pointers */
	struct vjlink_context *ctx = vjlink_get_context();
	if (ctx->compositor_weak &&
	    obs_weak_source_references_source(ctx->compositor_weak, comp->source)) {
		obs_weak_source_release(ctx->compositor_weak);
		ctx->compositor_weak = NULL;
	}
	ctx->active_band_fx = NULL;
	ctx->active_media_layers = NULL;
	ctx->active_source_triggers = NULL;

	if (comp->logo_worker_threaded) {
		pthread_join(comp->logo_worker, NULL);
		comp->logo_worker_threaded = false;
	}

	obs_enter_graphics();
	vjlink_image_free(&comp->logo_worker_img);
	if (comp->logo_loaded) {
		vjlink_image_free(&comp->logo_image);
		comp->logo_loaded = false;
	}
	if (comp->logo_loaded2) {
		vjlink_image_free(&comp->logo_image2);
		comp->logo_loaded2 = false;
	}
	if (comp->logo_loaded3) {
		vjlink_image_free(&comp->logo_image3);
		comp->logo_loaded3 = false;
	}
	vjlink_media_layers_destroy(&comp->media_layers);
	if (comp->renderer)
		vjlink_compositor_destroy_renderer(comp->renderer);
	obs_leave_graphics();
	ctx->logo_texture = NULL;
	ctx->logo_texture2 = NULL;
	ctx->logo_texture3 = NULL;
	ctx->compositor_output = NULL;

	free(comp);
	blog(LOG_INFO, "[VJLink] Compositor source destroyed");
}

static void vjlink_compositor_update(void *data, obs_data_t *settings)
{
	struct vjlink_compositor_data *comp = data;
	uint32_t new_width = (uint32_t)obs_data_get_int(settings, "width");
	uint32_t new_height = (uint32_t)obs_data_get_int(settings, "height");

	/* update() runs on the UI thread: only record the new size, the
	 * render targets are recreated in video_render (graphics thread). */
	if (new_width > 0 && new_width != comp->width) {
		comp->width = new_width;
		comp->needs_resize = true;
	}
	if (new_height > 0 && new_height != comp->height) {
		comp->height = new_height;
		comp->needs_resize = true;
	}

	const char *effect = obs_data_get_string(settings, "effect");
	if (effect && strcmp(effect, comp->active_effect) != 0) {
		strncpy(comp->active_effect, effect, sizeof(comp->active_effect) - 1);
		comp->needs_effect_update = true;
		vjlink_animator_clear();
	}

	/* Preset dropdown: apply when the selection changes (also restores
	 * the saved preset when the source is loaded). */
	const char *preset = obs_data_get_string(settings, "preset");
	if (preset && strcmp(preset, comp->preset_setting) != 0) {
		strncpy(comp->preset_setting, preset, sizeof(comp->preset_setting) - 1);
		comp->preset_setting[sizeof(comp->preset_setting) - 1] = '\0';
		if (preset[0]) {
			uint32_t count = vjlink_preset_get_count();
			for (uint32_t i = 0; i < count; i++) {
				struct vjlink_preset *pr = vjlink_preset_get(i);
				if (pr && strcmp(pr->id, preset) == 0) {
					vjlink_preset_set_index((int)i);
					comp->needs_effect_update = false;
					break;
				}
			}
		}
	}
	const char *logo_mesh = obs_data_get_string(settings, "logo_mesh_path");
	if (!logo_mesh) logo_mesh = "";
	if (strcmp(logo_mesh, comp->logo_mesh_path) != 0) {
		strncpy(comp->logo_mesh_path, logo_mesh,
		        sizeof(comp->logo_mesh_path) - 1);
		comp->logo_mesh_path[sizeof(comp->logo_mesh_path) - 1] = '\0';
		struct vjlink_context *ctx = vjlink_get_context();
		strncpy(ctx->pending_logo_mesh_path, comp->logo_mesh_path,
		        sizeof(ctx->pending_logo_mesh_path) - 1);
		ctx->pending_logo_mesh_path[sizeof(ctx->pending_logo_mesh_path) - 1] = '\0';
		ctx->logo_mesh_pending = true;
	}

	/* Transparent background toggle */
	bool tbg = obs_data_get_bool(settings, "transparent_bg");
	if (comp->renderer)
		comp->renderer->transparent_bg = tbg;

	/* Debug overlay toggle */
	if (comp->renderer)
		comp->renderer->debug_overlay = obs_data_get_bool(settings, "debug_overlay");

	/* Update error display */
	{
		struct vjlink_context *c = vjlink_get_context();
		if (c->has_error)
			obs_data_set_string(settings, "last_error_display", c->last_error);
	}

	/* Logo image paths (3 slots) */
	const char *logo_keys[3] = { "logo_path", "logo_path2", "logo_path3" };
	char *comp_paths[3] = { comp->logo_path, comp->logo_path2, comp->logo_path3 };
	bool *needs_load[3] = {
		&comp->logo_needs_load, &comp->logo_needs_load2, &comp->logo_needs_load3
	};
	for (int li = 0; li < 3; li++) {
		const char *logo = obs_data_get_string(settings, logo_keys[li]);
		char logo_clean[512] = {0};
		if (logo) {
			size_t len = strlen(logo);
			const char *start = logo;
			if (len >= 2 && (logo[0] == '"' || logo[0] == '\'') &&
			    (logo[len-1] == '"' || logo[len-1] == '\'')) {
				start = logo + 1;
				len -= 2;
			}
			if (len >= sizeof(logo_clean)) len = sizeof(logo_clean) - 1;
			memcpy(logo_clean, start, len);
			logo_clean[len] = '\0';
		}
		if (strcmp(logo_clean, comp_paths[li]) != 0) {
			strncpy(comp_paths[li], logo_clean, 511);
			comp_paths[li][511] = '\0';
			*needs_load[li] = true;
		}
	}

	/* Read custom effect parameters from OBS UI sliders.
	 * Only keys the user actually set are applied, otherwise the
	 * metadata defaults (and WebSocket-set values) are kept. If the
	 * effect changes, the new node is filled on the render thread. */
	if (comp->renderer && comp->renderer->chain_length > 0 &&
	    !comp->needs_effect_update) {
		struct vjlink_effect_node *node = &comp->renderer->chain[0];
		if (node->entry) {
			/* Requested values are the source of truth; the strobe
			 * limiter derives the rendered value from them */
			vjlink_props_read_effect_params(settings, node->entry,
				node->requested_param_values);
			for (uint32_t i = 0; i < node->entry->param_count; i++) {
				memcpy(node->param_values[i],
				       node->requested_param_values[i],
				       sizeof(float) * 4);
				node->param_values[i][0] = vjlink_strobe_limit_rate(
					node->entry->params[i].name,
					node->requested_param_values[i][0]);
			}
		}
	}

	/* Mark band effects for update */
	comp->needs_band_update = true;

	comp->media_layers.width = comp->width;
	comp->media_layers.height = comp->height;

	struct vjlink_context *ctx = vjlink_get_context();
	ctx->compositor_width = comp->width;
	ctx->compositor_height = comp->height;
}

static uint32_t vjlink_compositor_get_width(void *data)
{
	return ((struct vjlink_compositor_data *)data)->width;
}

static uint32_t vjlink_compositor_get_height(void *data)
{
	return ((struct vjlink_compositor_data *)data)->height;
}

static obs_properties_t *vjlink_compositor_properties(void *data)
{
	struct vjlink_compositor_data *comp = data;

	obs_properties_t *props = obs_properties_create();

	/* Resolution group */
	obs_properties_t *res_group = obs_properties_create();
	obs_properties_add_int(res_group, "width",
		obs_module_text("VJLinkCompositor.Width"),
		320, 7680, 1);
	obs_properties_add_int(res_group, "height",
		obs_module_text("VJLinkCompositor.Height"),
		240, 4320, 1);
	obs_properties_add_group(props, "resolution_group",
		"Resolution", OBS_GROUP_NORMAL, res_group);

	/* Transparent background toggle */
	obs_properties_add_bool(props, "transparent_bg",
		"Transparent Background");

	/* Debug overlay */
	obs_properties_add_bool(props, "debug_overlay",
		"Debug Overlay (Bands/BPM/FPS)");

	/* Logo images (up to 3 slots) */
	obs_properties_add_path(props, "logo_path", "Logo Image 1",
		OBS_PATH_FILE,
		"Image Files (*.png *.jpg *.jpeg *.gif *.bmp);;All Files (*.*)",
		NULL);
	obs_properties_add_path(props, "logo_path2", "Logo Image 2",
		OBS_PATH_FILE,
		"Image Files (*.png *.jpg *.jpeg *.gif *.bmp);;All Files (*.*)",
		NULL);
	obs_properties_add_path(props, "logo_path3", "Logo Image 3",
		OBS_PATH_FILE,
		"Image Files (*.png *.jpg *.jpeg *.gif *.bmp);;All Files (*.*)",
		NULL);
	obs_properties_add_path(props, "logo_mesh_path", "3D Logo Datei",
		OBS_PATH_FILE, "VJLink 3D Logo (*.vjmesh)", NULL);

	/* Effect selection (categorized dropdown). Rebuild the param
	 * sliders when the selection changes. */
	vjlink_props_add_effect_list(props, "effect",
		obs_module_text("VJLinkCompositor.Effect"));
	obs_property_set_modified_callback(obs_properties_get(props, "effect"),
		vjlink_props_effect_modified);
	obs_properties_add_bool(props, "restore_effect_on_start",
		"Restore last effect on OBS start");

	/* Preset selection */
	vjlink_props_add_preset_list(props, "preset",
		obs_module_text("VJLinkCompositor.Preset"));

	/* Dynamic effect parameters */
	if (comp && comp->active_effect[0])
		vjlink_props_add_effect_params(props, comp->active_effect);

	/* Per-Band Effect Assignment */
	obs_properties_t *band_group = obs_properties_create();
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		char key_effect[64], key_thresh[64], key_intens[64];
		char label[128];

		snprintf(key_effect, sizeof(key_effect), "band_%s_effect", band_keys[i]);
		snprintf(key_thresh, sizeof(key_thresh), "band_%s_threshold", band_keys[i]);
		snprintf(key_intens, sizeof(key_intens), "band_%s_intensity", band_keys[i]);

		snprintf(label, sizeof(label), "%s Effect", band_names[i]);
		vjlink_props_add_effect_list(band_group, key_effect, label);

		snprintf(label, sizeof(label), "%s Threshold", band_names[i]);
		obs_properties_add_float_slider(band_group, key_thresh, label,
			0.0, 1.0, 0.01);

		snprintf(label, sizeof(label), "%s Intensity", band_names[i]);
		obs_properties_add_float_slider(band_group, key_intens, label,
			0.0, 2.0, 0.01);
	}
	obs_properties_add_group(props, "band_effects_group",
		"Per-Band Effects", OBS_GROUP_NORMAL, band_group);

	/* Last error display (read-only info box) */
	{
		struct vjlink_context *ctx = vjlink_get_context();
		if (ctx->has_error && ctx->last_error[0]) {
			/* OBS_TEXT_INFO_WARNING is an info *subtype*; passed as
			 * the text type it equals OBS_TEXT_PASSWORD and the
			 * error was shown as a masked password field. */
			obs_property_t *err = obs_properties_add_text(props,
				"last_error_display", ctx->last_error,
				OBS_TEXT_INFO);
			obs_property_text_set_info_type(err,
				OBS_TEXT_INFO_WARNING);
		}
	}

	return props;
}

static void vjlink_compositor_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "width", 1920);
	obs_data_set_default_int(settings, "height", 1080);
	obs_data_set_default_string(settings, "effect", "");
	obs_data_set_default_bool(settings, "restore_effect_on_start", false);
	obs_data_set_default_bool(settings, "transparent_bg", false);
	obs_data_set_default_string(settings, "logo_mesh_path", "");

	/* Band effect defaults */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		char key[64];
		snprintf(key, sizeof(key), "band_%s_effect", band_keys[i]);
		obs_data_set_default_string(settings, key, "");
		snprintf(key, sizeof(key), "band_%s_threshold", band_keys[i]);
		obs_data_set_default_double(settings, key, 0.3);
		snprintf(key, sizeof(key), "band_%s_intensity", band_keys[i]);
		obs_data_set_default_double(settings, key, 1.0);
	}

	/* Set defaults for all effect params (per-effect keys) */
	vjlink_props_set_effect_param_defaults(settings);
}

/* Decodes comp->logo_worker_path off the graphics thread; the texture
 * is created on the graphics thread when logo_worker_done is seen */
static void *logo_decode_thread(void *data)
{
	struct vjlink_compositor_data *comp = data;
	os_set_thread_name("vjlink-logo-decode");
	vjlink_image_init(&comp->logo_worker_img, comp->logo_worker_path);
	os_atomic_set_bool(&comp->logo_worker_done, true);
	return NULL;
}

static void vjlink_compositor_tick(void *data, float seconds)
{
	struct vjlink_compositor_data *comp = data;
	vjlink_tick_time(seconds);
	vjlink_animator_update();
	vjlink_osc_tick();
	vjlink_state_tick();

	if (comp) {
		comp->frame_dirty = true;
		if (seconds > 0.0f && seconds < 1.0f)
			comp->pending_anim_ns += (uint64_t)(seconds * 1000000000.0f);

		/* Scene item visibility is changed here, outside the scene
		 * render pass that calls video_render. */
		vjlink_source_triggers_update(&comp->source_triggers, seconds);
	}
}

/* Internal render size for the GPU quality level: every effect renders at
 * this resolution and the result is scaled to the source size. Only three
 * shaders read the `quality` uniform, so this is what makes LOW/MEDIUM
 * actually save GPU time. */
static void internal_render_size(const struct vjlink_compositor_data *comp,
                                 uint32_t *w, uint32_t *h)
{
	int q = vjlink_get_context()->gpu_quality;
	float scale = q >= VJLINK_GPU_HIGH ? 1.0f :
	              q == VJLINK_GPU_MEDIUM ? 0.75f : 0.5f;
	uint32_t iw = (uint32_t)((float)comp->width * scale + 0.5f) & ~1u;
	uint32_t ih = (uint32_t)((float)comp->height * scale + 0.5f) & ~1u;
	*w = iw < 64 ? 64 : iw;
	*h = ih < 64 ? 64 : ih;
}

static void vjlink_compositor_video_render(void *data, gs_effect_t *obs_effect)
{
	UNUSED_PARAMETER(obs_effect);
	struct vjlink_compositor_data *comp = data;
	struct vjlink_context *ctx = vjlink_get_context();

	/* Check GPU capabilities once */
	if (!ctx->gpu_checked)
		vjlink_check_gpu_caps();

	/* Apply a resolution or GPU quality change */
	uint32_t render_w, render_h;
	internal_render_size(comp, &render_w, &render_h);
	if (comp->renderer && (comp->needs_resize ||
	    comp->renderer->width != render_w ||
	    comp->renderer->height != render_h)) {
		comp->needs_resize = false;
		vjlink_compositor_resize(comp->renderer, render_w, render_h);
		comp->has_cached_output = false;
		/* Old render targets are gone */
		ctx->compositor_output = NULL;
	}

	/* Lazy-init renderer (must be in graphics context) */
	if (!comp->renderer) {
		comp->renderer = vjlink_compositor_create_renderer(
			render_w, render_h);
		if (!comp->renderer)
			return;
		comp->needs_resize = false;
		comp->needs_effect_update = true;
		comp->needs_band_update = true;
		comp->startup_source_update_frames = 3;

		/* Set context pointer to band effects */
		ctx->active_band_fx = &comp->renderer->band_fx;
	}

	/* Load/reload logo images (3 slots) */
	{
		char *paths[3] = { comp->logo_path, comp->logo_path2, comp->logo_path3 };
		vjlink_image_t *images[3] = {
			&comp->logo_image, &comp->logo_image2, &comp->logo_image3
		};
		bool *loaded[3] = {
			&comp->logo_loaded, &comp->logo_loaded2, &comp->logo_loaded3
		};
		bool *needs_load2[3] = {
			&comp->logo_needs_load, &comp->logo_needs_load2, &comp->logo_needs_load3
		};
		gs_texture_t **ctx_tex[3] = {
			&ctx->logo_texture, &ctx->logo_texture2, &ctx->logo_texture3
		};
		/* Hand over a finished background decode */
		if (comp->logo_worker_busy &&
		    os_atomic_load_bool(&comp->logo_worker_done)) {
			if (comp->logo_worker_threaded) {
				pthread_join(comp->logo_worker, NULL);
				comp->logo_worker_threaded = false;
			}
			comp->logo_worker_busy = false;
			int li = comp->logo_worker_slot;
			/* Path changed again meanwhile: drop this result */
			bool stale = *needs_load2[li] ||
				strcmp(paths[li], comp->logo_worker_path) != 0;
			if (stale || !comp->logo_worker_img.loaded) {
				if (!stale)
					blog(LOG_WARNING,
					     "[VJLink] Failed to load logo %d: %s",
					     li + 1, paths[li]);
				vjlink_image_free(&comp->logo_worker_img);
			} else {
				if (*loaded[li]) {
					vjlink_image_free(images[li]);
					*ctx_tex[li] = NULL;
				}
				*images[li] = comp->logo_worker_img;
				vjlink_image_init_texture(images[li]);
				*loaded[li] = true;
				blog(LOG_INFO, "[VJLink] Logo %d loaded: %s",
				     li + 1, paths[li]);
			}
			memset(&comp->logo_worker_img, 0,
			       sizeof(comp->logo_worker_img));
		}

		for (int li = 0; li < 3 && !comp->logo_worker_busy; li++) {
			if (!*needs_load2[li])
				continue;
			*needs_load2[li] = false;
			if (!paths[li][0]) {
				/* Logo removed */
				if (*loaded[li]) {
					vjlink_image_free(images[li]);
					*loaded[li] = false;
					*ctx_tex[li] = NULL;
				}
				continue;
			}
			comp->logo_worker_slot = li;
			strncpy(comp->logo_worker_path, paths[li],
			        sizeof(comp->logo_worker_path) - 1);
			comp->logo_worker_path[sizeof(comp->logo_worker_path) - 1] = '\0';
			memset(&comp->logo_worker_img, 0,
			       sizeof(comp->logo_worker_img));
			os_atomic_set_bool(&comp->logo_worker_done, false);
			comp->logo_worker_busy = true;
			if (pthread_create(&comp->logo_worker, NULL,
			                   logo_decode_thread, comp) == 0)
				comp->logo_worker_threaded = true;
			else
				logo_decode_thread(comp); /* fallback: inline */
		}
	}

	/* Check for WebSocket debug overlay override */
	if (ctx->debug_overlay_pending && comp->renderer) {
		ctx->debug_overlay_pending = false;
		comp->renderer->debug_overlay = ctx->pending_debug_overlay;
		obs_data_t *s = obs_source_get_settings(comp->source);
		if (s) {
			obs_data_set_bool(s, "debug_overlay", ctx->pending_debug_overlay);
			obs_data_release(s);
		}
	}

	/* Check for WebSocket transparent_bg override */
	if (ctx->transparent_bg_pending && comp->renderer) {
		ctx->transparent_bg_pending = false;
		comp->renderer->transparent_bg = ctx->pending_transparent_bg;
		/* Also update OBS settings so update() doesn't overwrite */
		obs_data_t *s = obs_source_get_settings(comp->source);
		if (s) {
			obs_data_set_bool(s, "transparent_bg", ctx->pending_transparent_bg);
			obs_data_release(s);
		}
	}

	/* Check for WebSocket logo override (3 slots) */
	if (ctx->logo_mesh_pending) {
		ctx->logo_mesh_pending = false;
		memcpy(ctx->logo_mesh_path, ctx->pending_logo_mesh_path,
		       sizeof(ctx->logo_mesh_path));
	}
	{
		char *comp_paths[3] = { comp->logo_path, comp->logo_path2, comp->logo_path3 };
		char *pend_paths[3] = {
			ctx->pending_logo_path, ctx->pending_logo_path2, ctx->pending_logo_path3
		};
		volatile bool *pend_flags[3] = {
			&ctx->logo_pending, &ctx->logo_pending2, &ctx->logo_pending3
		};
		bool *needs_load3[3] = {
			&comp->logo_needs_load, &comp->logo_needs_load2, &comp->logo_needs_load3
		};
		for (int li = 0; li < 3; li++) {
			if (*pend_flags[li]) {
				*pend_flags[li] = false;
				strncpy(comp_paths[li], pend_paths[li], 511);
				comp_paths[li][511] = '\0';
				*needs_load3[li] = true;
			}
		}
	}

	/* Render the heavy part only once per OBS frame (see frame_dirty) */
	bool do_render = comp->frame_dirty || !comp->has_cached_output;
	uint64_t anim_ns = 0;
	if (do_render) {
		comp->frame_dirty = false;
		anim_ns = comp->pending_anim_ns;
		comp->pending_anim_ns = 0;

		ctx->compositor_frame_ts = obs_get_video_frame_time();

		/* Real compositor frame rate for the diagnostics panel */
		uint64_t now = os_gettime_ns();
		if (!comp->fps_window_start_ns)
			comp->fps_window_start_ns = now;
		comp->fps_window_frames++;
		uint64_t dt = now - comp->fps_window_start_ns;
		if (dt >= 1000000000ULL) {
			ctx->render_fps = (float)((double)comp->fps_window_frames * 1e9 / (double)dt);
			comp->fps_window_frames = 0;
			comp->fps_window_start_ns = now;
		}

		/* Mirror toggles for GetState (UI sync) */
		if (comp->renderer) {
			ctx->state_transparent_bg = comp->renderer->transparent_bg;
			ctx->state_debug_overlay = comp->renderer->debug_overlay;
		}
	}

	/* Update logo textures for GIF animation + sync to context (3 slots).
	 * vjlink_image_tick() takes elapsed *nanoseconds* (uint64); the
	 * former 0.016667f argument truncated to 0 and GIFs never moved. */
	{
		vjlink_image_t *images[3] = {
			&comp->logo_image, &comp->logo_image2, &comp->logo_image3
		};
		bool loaded[3] = {
			comp->logo_loaded, comp->logo_loaded2, comp->logo_loaded3
		};
		gs_texture_t **ctx_tex[3] = {
			&ctx->logo_texture, &ctx->logo_texture2, &ctx->logo_texture3
		};
		for (int li = 0; li < 3; li++) {
			if (loaded[li]) {
				if (anim_ns && vjlink_image_tick(images[li], anim_ns))
					vjlink_image_update_texture(images[li]);
				*ctx_tex[li] = images[li]->texture;
			}
		}
	}

	/* Check for WebSocket effect override.
	 * If quantize > 0, hold the change until the next BPM-aligned beat:
	 *   1 = next beat, 4 = next bar, 8 = next 2 bars. */
	if (ctx->effect_pending && comp->renderer) {
		bool apply_now = true;
		int q = ctx->pending_effect_quantize;
		/* Without a usable beat (silence, BPM detection off) a quantized
		 * switch would wait forever: apply it right away. Also never
		 * wait longer than 8 s (2 bars at 60 BPM). */
		bool beat_usable = ctx->bpm > 0.0f && ctx->beat_confidence >= 0.1f &&
			ctx->beat_active > 0.5f;
		bool waited_too_long = ctx->pending_effect_since_ns &&
			os_gettime_ns() - ctx->pending_effect_since_ns > 8000000000ULL;
		if (q > 0 && beat_usable && !waited_too_long) {
			/* Snap to the next multiple of q on the shared beat grid
			 * (the same grid beat_2_1/beat_4_1 use): BAR = next bar
			 * line, not "4 beats after the click". */
			uint32_t anchor = ctx->pending_effect_beat_anchor;
			uint32_t target = (anchor / (uint32_t)q + 1u) * (uint32_t)q;
			/* Signed compare via subtraction for wrap safety */
			int32_t diff = (int32_t)(ctx->beat_count - target);
			apply_now = (diff >= 0);
		}

		if (apply_now) {
			ctx->effect_pending = false;
			ctx->pending_effect_quantize = 0;
			if (ctx->pending_effect[0]) {
				strncpy(comp->active_effect, ctx->pending_effect,
				        sizeof(comp->active_effect) - 1);
				vjlink_compositor_set_effect(comp->renderer,
					comp->active_effect);
			} else {
				comp->active_effect[0] = '\0';
				vjlink_compositor_chain_clear(comp->renderer);
			}
			comp->needs_effect_update = false;
			/* Keep OBS source settings in sync with selections made through
			 * the VJLink UI. Otherwise a cleared effect returns on restart. */
			obs_data_t *settings = obs_source_get_settings(comp->source);
			if (settings) {
				obs_data_set_string(settings, "effect", comp->active_effect);
				obs_data_release(settings);
			}
		}
	}

	/* Apply pending chain replacement (multi-effect stack from UI) */
	if (ctx->pending_chain_replace && comp->renderer) {
		pthread_mutex_lock(&ctx->mutex);
		ctx->pending_chain_replace = false;
		int n = ctx->pending_chain_count;
		if (n > VJLINK_MAX_CHAIN) n = VJLINK_MAX_CHAIN;

		/* Same effects in the same order (e.g. the UI's opacity or
		 * blend control re-sending SetChain on every slider step):
		 * only update blend mode/alpha. Rebuilding the chain reset
		 * every layer's params to their defaults on each step. */
		struct vjlink_compositor *r = comp->renderer;
		uint32_t matched = 0;
		bool same_layout = true;
		for (int i = 0; i < n && same_layout; i++) {
			const char *id = ctx->pending_chain[i].effect_id;
			if (!id[0])
				continue;
			if (matched >= r->chain_length ||
			    strcmp(r->chain[matched].effect_id, id) != 0)
				same_layout = false;
			matched++;
		}
		if (matched != r->chain_length)
			same_layout = false;

		if (same_layout) {
			uint32_t slot = 0;
			for (int i = 0; i < n; i++) {
				if (!ctx->pending_chain[i].effect_id[0])
					continue;
				r->chain[slot].blend_mode = (enum vjlink_blend_mode)
					ctx->pending_chain[i].blend_mode;
				r->chain[slot].blend_alpha =
					ctx->pending_chain[i].blend_alpha;
				slot++;
			}
		} else {
			vjlink_compositor_chain_clear(r);
			for (int i = 0; i < n; i++) {
				const char *id = ctx->pending_chain[i].effect_id;
				if (!id[0]) continue;
				vjlink_compositor_chain_add(
					r, id,
					(enum vjlink_blend_mode)ctx->pending_chain[i].blend_mode,
					ctx->pending_chain[i].blend_alpha);
			}
		}
		/* Track active_effect as the first slot for UI sync */
		if (n > 0)
			strncpy(comp->active_effect, ctx->pending_chain[0].effect_id,
			        sizeof(comp->active_effect) - 1);
		else
			comp->active_effect[0] = '\0';
		pthread_mutex_unlock(&ctx->mutex);
		comp->needs_effect_update = false;
		/* Keep the OBS source setting in sync with the UI selection */
		obs_data_t *settings = obs_source_get_settings(comp->source);
		if (settings) {
			obs_data_set_string(settings, "effect", comp->active_effect);
			obs_data_release(settings);
		}
	}

	/* Update effect selection if changed via OBS properties */
	if (comp->needs_effect_update && comp->renderer) {
		comp->needs_effect_update = false;

		if (comp->active_effect[0]) {
			vjlink_compositor_set_effect(comp->renderer,
				comp->active_effect);
			/* Apply the user's saved OBS slider values for it */
			struct vjlink_effect_node *node = &comp->renderer->chain[0];
			obs_data_t *settings = obs_source_get_settings(comp->source);
			if (settings && comp->renderer->chain_length > 0 && node->entry)
				vjlink_props_read_effect_params(settings, node->entry,
					node->param_values);
			obs_data_release(settings);
		} else {
			vjlink_compositor_chain_clear(comp->renderer);
		}
	}

	/* Sync active effect ID to global context for UI polling */
	if (strcmp(ctx->active_effect_id, comp->active_effect) != 0)
		strncpy(ctx->active_effect_id, comp->active_effect,
		        sizeof(ctx->active_effect_id) - 1);

	/* Apply pending WebSocket param changes on render thread. While a
	 * beat-quantized effect switch is waiting, keep them queued: they
	 * belong to the incoming effect (pads send effect + params at once)
	 * and would otherwise hit the outgoing one and be lost. */
	if (ctx->pending_param_count > 0 && comp->renderer &&
	    !(ctx->effect_pending && ctx->pending_effect_quantize > 0)) {
		pthread_mutex_lock(&ctx->mutex);
		int count = ctx->pending_param_count;
		ctx->pending_param_count = 0;
		for (int p = 0; p < count; p++) {
			vjlink_compositor_set_chain_param(
				comp->renderer,
				(uint32_t)ctx->pending_params[p].chain_index,
				ctx->pending_params[p].name,
				ctx->pending_params[p].value);
		}
		pthread_mutex_unlock(&ctx->mutex);
	}

	/* Compile one queued effect per rendered frame (after the frame's
	 * own effects are known, so nothing visible waits on it) */
	if (do_render && ctx->prewarm_count > 0) {
		char id[64] = {0};
		pthread_mutex_lock(&ctx->mutex);
		if (ctx->prewarm_count > 0) {
			ctx->prewarm_count--;
			memcpy(id, ctx->prewarm_ids[ctx->prewarm_count], sizeof(id));
		}
		pthread_mutex_unlock(&ctx->mutex);
		struct vjlink_effect_entry *e = vjlink_effect_system_find(id);
		if (e && !e->loaded && !e->compile_failed)
			vjlink_effect_ensure_loaded(e);
	}

	/* Preset animations drive their params once per rendered frame */
	if (do_render && comp->renderer)
		vjlink_animator_apply(comp->renderer);

	/* A newly enabled/lowered limiter must also clamp rates that were
	 * already active before the SetMacros request arrived. */
	if (ctx->strobe_rate_limit_pending && comp->renderer) {
		ctx->strobe_rate_limit_pending = false;
		vjlink_compositor_apply_strobe_rate_limit(comp->renderer);
		vjlink_band_effects_apply_strobe_rate_limit(&comp->renderer->band_fx);
	}

	/* Update per-band effect assignments */
	if (comp->needs_band_update && comp->renderer) {
		comp->needs_band_update = false;
		obs_data_t *settings = obs_source_get_settings(comp->source);
		if (settings) {
			for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
				char key[64];
				snprintf(key, sizeof(key), "band_%s_effect", band_keys[i]);
				const char *eff = obs_data_get_string(settings, key);
				snprintf(key, sizeof(key), "band_%s_threshold", band_keys[i]);
				float thresh = (float)obs_data_get_double(settings, key);
				snprintf(key, sizeof(key), "band_%s_intensity", band_keys[i]);
				float intens = (float)obs_data_get_double(settings, key);

				if (!eff)
					eff = "";
				if (comp->band_applied_valid[i] &&
				    strcmp(comp->band_applied_effect[i], eff) == 0 &&
				    comp->band_applied_threshold[i] == thresh &&
				    comp->band_applied_intensity[i] == intens)
					continue;

				strncpy(comp->band_applied_effect[i], eff,
				        sizeof(comp->band_applied_effect[i]) - 1);
				comp->band_applied_threshold[i] = thresh;
				comp->band_applied_intensity[i] = intens;
				comp->band_applied_valid[i] = true;

				vjlink_band_effects_set_slot(
					&comp->renderer->band_fx, i,
					eff, thresh, intens);
			}
			obs_data_release(settings);
		}
	}

	/* Band slots restored from the saved state at startup (after the
	 * OBS-settings bands above, so they win like they did when saved) */
	if (ctx->restore_bands_pending && comp->renderer) {
		pthread_mutex_lock(&ctx->mutex);
		ctx->restore_bands_pending = false;
		struct vjlink_band_effects *bfx = &comp->renderer->band_fx;
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			const char *eff = ctx->restore_bands[i].effect_id;
			if (!eff[0])
				continue;
			vjlink_band_effects_set_slot(bfx, i, eff,
				ctx->restore_bands[i].threshold,
				ctx->restore_bands[i].intensity);
			vjlink_band_effects_set_slot_response(bfx, i,
				ctx->restore_bands[i].attack,
				ctx->restore_bands[i].release,
				ctx->restore_bands[i].hold);
			struct vjlink_band_slot *slot = &bfx->slots[i];
			slot->blend_mode = (enum vjlink_blend_mode)ctx->restore_bands[i].blend_mode;
			slot->blend_alpha = ctx->restore_bands[i].blend_alpha;
			for (int p = 0; slot->entry && p < ctx->restore_bands[i].param_count; p++) {
				for (uint32_t k = 0; k < slot->entry->param_count; k++) {
					if (strcmp(slot->entry->params[k].name,
					           ctx->restore_bands[i].params[p].name) == 0) {
						slot->param_values[k][0] = ctx->restore_bands[i].params[p].value;
						break;
					}
				}
			}
		}
		pthread_mutex_unlock(&ctx->mutex);
	}

	/* Blackout: render black and skip everything */
	if (vjlink_is_blackout()) {
		ctx->compositor_output = NULL; /* video walls go black too */
		gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
		gs_eparam_t *color_param = gs_effect_get_param_by_name(solid, "color");
		struct vec4 black;
		vec4_zero(&black);
		black.w = 1.0f;
		gs_effect_set_vec4(color_param, &black);
		while (gs_effect_loop(solid, "Solid")) {
			gs_draw_sprite(NULL, 0, comp->width, comp->height);
		}
		return;
	}

	if (comp->renderer) {
		gs_texture_t *output;
		if (do_render) {
			/* Render media layers into an offscreen base texture
			 * first. This lets filter/post effects (glitch, VHS,
			 * datamosh, feedback) process user media instead of
			 * being drawn before it. */
			gs_texture_t *media_base = vjlink_media_layers_render_texture(
				&comp->media_layers, comp->renderer->width,
				comp->renderer->height, anim_ns);

			/* Render the effect chain (also handles band effects
			 * when chain_length==0) */
			output = vjlink_compositor_render(comp->renderer, media_base);
			comp->cached_output = output;
			comp->has_cached_output = true;
		} else {
			/* Additional view in the same frame: reuse the result */
			output = comp->cached_output;
		}

		if (output) {
			/* Always push a blend state so OBS' default SRC_ALPHA blend
			 * doesn't leak into our output. Shaders write alpha = max(r,g,b)
			 * which would otherwise make dark regions transparent even when
			 * transparent_bg is OFF. */
			gs_blend_state_push();
			if (comp->renderer->transparent_bg) {
				/* Transparent mode: luma_alpha produces premultiplied RGB,
				 * composite over sources below with ONE/INVSRCALPHA. */
				gs_enable_blending(true);
				gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
			} else {
				/* Opaque mode: ignore shader alpha, write RGB as-is. */
				gs_enable_blending(false);
			}

			/* Draw the compositor output to screen */
			gs_effect_t *default_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
			gs_eparam_t *img = gs_effect_get_param_by_name(default_effect, "image");
			gs_effect_set_texture(img, output);

			while (gs_effect_loop(default_effect, "Draw")) {
				gs_draw_sprite(output, 0, comp->width, comp->height);
			}

			gs_blend_state_pop();

			/* Final frame for video wall sources (it used to be the
			 * feedback buffer: no band effects, and stale when only
			 * band effects were active) */
			if (do_render)
				ctx->compositor_output = comp->renderer->wall_output;
		} else {
			/* An empty effect/band chain with no media must be inert.
			 * The opaque-canvas preference applies to an actual rendered
			 * effect, not to a source with nothing selected. */
			ctx->compositor_output = NULL;
		}
	}

	/* (Source triggers are updated in video_tick) */
	if (comp->startup_source_update_frames > 0 &&
	    --comp->startup_source_update_frames == 0 &&
	    strcmp(comp->active_effect, "screen_ring") == 0) {
		obs_source_t *source = obs_source_get_ref(comp->source);
		if (source)
			obs_queue_task(OBS_TASK_UI, reapply_source_settings_on_ui,
			               source, false);
	}
}

struct obs_source_info vjlink_compositor_source_info = {
	.id             = "vjlink_compositor_source",
	.type           = OBS_SOURCE_TYPE_INPUT,
	.output_flags   = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB,
	.get_name       = vjlink_compositor_name,
	.create         = vjlink_compositor_create,
	.destroy        = vjlink_compositor_destroy,
	.update         = vjlink_compositor_update,
	.get_width      = vjlink_compositor_get_width,
	.get_height     = vjlink_compositor_get_height,
	.get_properties = vjlink_compositor_properties,
	.get_defaults   = vjlink_compositor_defaults,
	.video_render   = vjlink_compositor_video_render,
	.video_tick     = vjlink_compositor_tick,
};
