#pragma once

#include "vjlink_context.h"
#include "audio_routing.h"
#include <obs-module.h>
#include <graphics/graphics.h>
#include <graphics/effect.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum number of custom parameters per effect */
#define VJLINK_MAX_PARAMS 160

/* Maximum registered effects */
#define VJLINK_MAX_REGISTERED_EFFECTS 128

/* Blend modes for effect chain layers */
enum vjlink_blend_mode {
	VJLINK_BLEND_NORMAL = 0,
	VJLINK_BLEND_ADD,
	VJLINK_BLEND_MULTIPLY,
	VJLINK_BLEND_SCREEN,
};

/* Parameter types */
enum vjlink_param_type {
	VJLINK_PARAM_FLOAT = 0,
	VJLINK_PARAM_INT,
	VJLINK_PARAM_BOOL,
	VJLINK_PARAM_COLOR,  /* float4 RGBA */
	VJLINK_PARAM_VEC2,
	VJLINK_PARAM_VEC4,
};

/* Custom parameter definition (from JSON metadata) */
struct vjlink_param_def {
	char                   name[64];
	char                   label[128];
	enum vjlink_param_type type;
	float                  default_val[4]; /* up to vec4 */
	float                  min_val;
	float                  max_val;
	float                  step;
	/* Internal param (metadata "hidden", per-character text indices):
	 * driven by the Web UI, not shown as an OBS property slider */
	bool                   hidden;
};

/* An effect's own reaction to the music, declared in its metadata
 * ("reactions"): while the effect renders, param += shaped(source) *
 * range * amount * drive. The effect decides what moves on what. */
struct vjlink_reaction {
	int   param_index;
	int   source;      /* enum vjlink_reaction_source */
	float amount;      /* share of the param range, may be negative */
	int   curve;       /* 0 linear, 1 punch, 2 soft, 3 gate, 4 stomp */
	float smoothing;   /* 0..0.95 per 50 ms */
	float state;       /* smoothing state */
};


/* Loaded effect entry */
struct vjlink_effect_entry {
	char             id[64];          /* e.g. "plasma_classic" */
	char             name[128];       /* display name */
	char             category[32];    /* e.g. "plasma" */
	char             effect_path[512];
	gs_effect_t     *effect;          /* compiled OBS effect */
	bool             loaded;
	/* Last compile failed: not retried every frame (a failing shader
	 * used to be recompiled 60x per second), only once the file
	 * changes - see vjlink_effect_check_hot_reload(). */
	bool             compile_failed;
	/* Texture params, reset to the fallback each frame (a texture from
	 * a destroyed render target must never stay bound) */
#define VJLINK_MAX_TEX_PARAMS 16
	gs_eparam_t     *tex_params[VJLINK_MAX_TEX_PARAMS];
	uint32_t         tex_param_count;
	bool             load_attempted;  /* suppress per-frame retries after failure */
	bool             hidden;          /* true = not shown in UI dropdowns */
	/* Own audio reactions (metadata "reactions") */
	struct vjlink_reaction reactions[VJLINK_MAX_REACTIONS];
	uint32_t         reaction_count;
	/* Metadata reactions (the effect's default) and the user's music
	 * routing (audio_routing.h), refreshed when its version changes */
	struct vjlink_reaction default_reactions[VJLINK_MAX_REACTIONS];
	uint32_t         default_reaction_count;
	struct vjlink_input_route routes[VJLINK_IN_COUNT];
	uint32_t         routing_version;
	int              drive_index;     /* "audio_drive"-style param, -1 = none */
	uint64_t         reaction_last_ns;
	time_t           file_mtime;      /* last modification time for hot-reload */

	/* Standard uniform handles (cached) */
	gs_eparam_t     *p_view_proj;
	gs_eparam_t     *p_audio_tex;
	gs_eparam_t     *p_image;       /* "image" uniform (filter effects) */
	gs_eparam_t     *p_input_tex;   /* "input_tex" uniform (alt name) */
	gs_eparam_t     *p_prev_tex;
	gs_eparam_t     *p_resolution;
	gs_eparam_t     *p_time;
	gs_eparam_t     *p_bands;
	gs_eparam_t     *p_bands_raw;
	gs_eparam_t     *p_chronotensity;
	gs_eparam_t     *p_beat_phase;
	gs_eparam_t     *p_bpm;
	gs_eparam_t     *p_beat_confidence;
	gs_eparam_t     *p_onset_strength;
	gs_eparam_t     *p_rms;
	gs_eparam_t     *p_kick_onset;
	gs_eparam_t     *p_snare_onset;
	gs_eparam_t     *p_hat_onset;
	gs_eparam_t     *p_beat_1_4;
	gs_eparam_t     *p_beat_1_8;
	gs_eparam_t     *p_beat_1_16;
	gs_eparam_t     *p_beat_2_1;
	gs_eparam_t     *p_beat_4_1;
	gs_eparam_t     *p_beat_count;
	/* Higher-level audio features (optional uniforms) */
	gs_eparam_t     *p_bands_norm;
	gs_eparam_t     *p_beat_pulse;
	gs_eparam_t     *p_energy;
	gs_eparam_t     *p_brightness;
	gs_eparam_t     *p_energy_trend;
	gs_eparam_t     *p_drop;
	gs_eparam_t     *p_palette_id;
	gs_eparam_t     *p_quality;
	gs_eparam_t     *p_band_activation;
	gs_eparam_t     *p_macro_energy;
	gs_eparam_t     *p_macro_chaos;
	gs_eparam_t     *p_macro_speed;
	gs_eparam_t     *p_macro_color;
	gs_eparam_t     *p_strobe_safety;
	gs_eparam_t     *p_pad_trigger;
	gs_eparam_t     *p_pad_velocity;
	gs_eparam_t     *p_pad_index;
	gs_eparam_t     *p_has_input;     /* "has_input_source" uniform */
	gs_eparam_t     *p_logo_tex;     /* "logo_tex" uniform */
	gs_eparam_t     *p_logo_tex2;    /* "logo_tex2" uniform */
	gs_eparam_t     *p_logo_tex3;    /* "logo_tex3" uniform */

	/* Custom parameters */
	struct vjlink_param_def  params[VJLINK_MAX_PARAMS];
	gs_eparam_t             *param_handles[VJLINK_MAX_PARAMS];
	uint32_t                 param_count;
};

/* Effect chain node (runtime state) */
struct vjlink_effect_node {
	char                    effect_id[64];
	struct vjlink_effect_entry *entry;  /* pointer into registry */
	gs_texrender_t         *output;     /* this node's render target */
	bool                    enabled;
	uint64_t                activated_at_ns; /* monotonic effect-local clock */
	uint64_t                halo_ring_last_ns;
	float                   halo_ring_phase;
	float                   blend_alpha;
	enum vjlink_blend_mode  blend_mode;

	/* Current parameter values */
	float                   param_values[VJLINK_MAX_PARAMS][4];
	/* Unclamped user values, used to restore full rates when the optional
	 * strobe limiter is switched off again. */
	float                   requested_param_values[VJLINK_MAX_PARAMS][4];
};

/* Effect system interface */

/* Initialize the effect system: scan effects directory, load metadata */
bool vjlink_effect_system_init(void);

/* Shutdown and free all resources */
void vjlink_effect_system_shutdown(void);

/* Get effect registry count */
uint32_t vjlink_effect_system_get_count(void);

/* Get effect entry by index */
struct vjlink_effect_entry *vjlink_effect_system_get_entry(uint32_t index);

/* Get effect entry by ID */
struct vjlink_effect_entry *vjlink_effect_system_find(const char *effect_id);

/* Ensure an effect is compiled (call from graphics thread) */
bool vjlink_effect_ensure_loaded(struct vjlink_effect_entry *entry);

/*
 * Bind standard uniforms on an effect before drawing.
 * input_tex: the source/previous texture (can be NULL)
 * prev_tex: previous frame for feedback (can be NULL)
 * width, height: output dimensions
 */
void vjlink_effect_bind_uniforms(struct vjlink_effect_entry *entry,
                                 gs_texture_t *input_tex,
                                 gs_texture_t *prev_tex,
                                 uint32_t width, uint32_t height);

/* Bind all custom parameter values from a float[][4] array.
 * If values is NULL, uses the default values from metadata. */
void vjlink_effect_bind_custom_params(struct vjlink_effect_entry *entry,
                                       const float values[][4]);

/* Bind a custom parameter value */
void vjlink_effect_set_param_float(struct vjlink_effect_entry *entry,
                                   const char *name, float value);
void vjlink_effect_set_param_vec4(struct vjlink_effect_entry *entry,
                                  const char *name, const struct vec4 *value);

/* Hot-reload: check if effect file was modified, recompile if so.
 * Returns true if effect was reloaded. Call from graphics thread. */
bool vjlink_effect_check_hot_reload(struct vjlink_effect_entry *entry);

#ifdef __cplusplus
}
#endif
