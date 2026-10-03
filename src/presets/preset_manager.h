#pragma once

#include "rendering/effect_system.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VJLINK_MAX_PRESETS 256
#define VJLINK_MAX_ANIMS   16   /* animation bindings per chain node */

struct vjlink_compositor;

/* Preset animation binding */
struct vjlink_anim_binding {
	char  param_name[64];
	char  source_type[16];  /* "lfo", "audio_band", "band_norm", "beat_env",
	                         * "beat_pulse", "kick", "snare", "hat", "energy",
	                         * "brightness", "drop", "rms", "sequencer" */
	int   param_index;      /* index in the effect's metadata params, -1 = unknown */
	int   band_index;       /* for audio_band: 0-3 */
	int   lfo_index;        /* lfo/sequencer: global slot 0-3, -1 = inline LFO */
	float scale;            /* value = source * scale + offset */
	float offset;
	float decay_rate;       /* beat_env: decay per beat (config "decay") */
	/* Inline LFO ("waveform"/"freq" in the config) */
	int   waveform;         /* 0=sine 1=tri 2=saw 3=square 4=random */
	float frequency;        /* Hz, or cycles per beat when sync_to_beat */
	bool  sync_to_beat;
	/* Optional output range ("min"/"max"): value = min + source*(max-min) */
	bool  has_range;
	float range_min;
	float range_max;
	/* Live audio mapping from the Web UI (not a preset animation).
	 * value = base + shaped(source) * (range_max - range_min) * amount.
	 * A manual change of the param moves "base" instead of ending it. */
	bool  ui_mapping;
	float base;
	float amount;     /* share of the range, may be negative */
	float threshold;  /* 0..1: source below it counts as 0 */
	float smoothing;  /* 0..0.95, same scale as the Web UI (per 50 ms) */
	int   curve;      /* 0 linear, 1 punch, 2 soft, 3 gate, 4 stomp */
};

/* Preset definition */
struct vjlink_preset {
	char   id[64];
	char   name[128];
	char   category[32];
	char   description[256];

	/* Effect chain */
	struct {
		char                    effect_id[64];
		bool                    enabled;
		enum vjlink_blend_mode  blend_mode;
		float                   blend_alpha;
		/* Indexed like the effect's metadata params; only entries
		 * with param_set[i] were given by the preset file. */
		float                   params[VJLINK_MAX_PARAMS][4];
		bool                    param_set[VJLINK_MAX_PARAMS];
		struct vjlink_anim_binding anims[VJLINK_MAX_ANIMS];
		uint32_t                anim_count;
	} chain[VJLINK_MAX_CHAIN];
	uint32_t chain_length;

	/* LFO config */
	struct {
		int   waveform;     /* 0=sine, 1=tri, 2=saw, 3=square, 4=random */
		float frequency;
		float phase;
		bool  sync_to_beat;
	} lfo_config[VJLINK_NUM_LFOS];
};

/* Initialize preset manager */
bool vjlink_preset_manager_init(void);
void vjlink_preset_manager_shutdown(void);

/* Get preset count */
uint32_t vjlink_preset_get_count(void);

/* Get preset by index or ID */
struct vjlink_preset *vjlink_preset_get(uint32_t index);
struct vjlink_preset *vjlink_preset_find(const char *preset_id);

/* Load preset from JSON file */
bool vjlink_preset_load_file(const char *path);

/* Save current state as preset */
bool vjlink_preset_save_file(const char *path, const struct vjlink_preset *preset);

/* Apply preset to compositor */
bool vjlink_preset_apply(const char *preset_id, struct vjlink_compositor *comp);

/* Scan preset directories for .json files */
void vjlink_preset_scan_directory(const char *path);

/* Get total loaded preset count */
int vjlink_preset_manager_get_count(void);

/* Apply preset by index (hotkeys, WebSocket). Queues the full chain,
 * blend modes and preset params for the compositor render thread. */
bool vjlink_preset_apply_by_index(int index);

/* Apply preset by name (for websocket) */
bool vjlink_preset_apply_by_name(const char *name);

/* Set a single parameter on the active effect chain */
void vjlink_preset_set_param(const char *param_name, float value);

#ifdef __cplusplus
}
#endif
