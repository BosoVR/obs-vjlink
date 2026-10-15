#pragma once

/*
 * Per-effect music routing, set by the user and saved in the live state.
 *
 * Inputs: every shader reads the music through a fixed set of uniforms
 * (bands, kick_onset, beat_phase, ...). Each of them drives one layer of
 * the effect (flash, rings, glow, ...). An input route replaces what feeds
 * that uniform for one effect: its own signal scaled, another part of the
 * music, or nothing. This works for every effect without shader changes.
 *
 * Reactions: the effect's own param reactions (metadata "reactions") can
 * be replaced by a user list (param, source, amount, curve, smoothing).
 *
 * This file is plain C (no OBS/graphics) so it can be unit tested.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct cJSON;

#define VJLINK_MAX_REACTIONS 8

/* Parts of the music an input or a reaction can follow */
enum vjlink_reaction_source {
	VJLINK_REACT_KICK = 0, VJLINK_REACT_SNARE, VJLINK_REACT_HAT,
	VJLINK_REACT_BEAT, VJLINK_REACT_DROP, VJLINK_REACT_ENERGY,
	VJLINK_REACT_BRIGHTNESS, VJLINK_REACT_BUILD, VJLINK_REACT_BASS,
	VJLINK_REACT_MID, VJLINK_REACT_TREBLE, VJLINK_REACT_ONSET,
	VJLINK_REACT_LOWMID, VJLINK_REACT_HIGHMID, VJLINK_REACT_LEVEL,
	VJLINK_REACT_COUNT
};

/* Shader audio inputs that can be rerouted */
enum vjlink_route_input {
	VJLINK_IN_BASS = 0, VJLINK_IN_LOWMID, VJLINK_IN_HIGHMID,
	VJLINK_IN_TREBLE, VJLINK_IN_KICK, VJLINK_IN_SNARE, VJLINK_IN_HAT,
	VJLINK_IN_ONSET, VJLINK_IN_BEAT, VJLINK_IN_LEVEL,
	VJLINK_IN_COUNT
};

#define VJLINK_ROUTE_DEFAULT (-1) /* the input's own signal */
#define VJLINK_ROUTE_OFF     (-2) /* input silenced */

#define VJLINK_ROUTE_AMOUNT_MAX 3.0f

struct vjlink_input_route {
	int   source; /* VJLINK_ROUTE_DEFAULT, VJLINK_ROUTE_OFF or a source */
	float amount; /* 0..VJLINK_ROUTE_AMOUNT_MAX, 1 = unchanged */
};

struct vjlink_reaction_cfg {
	char  param[64];
	int   source;    /* enum vjlink_reaction_source */
	float amount;    /* share of the param range, -2..2 */
	int   curve;     /* 0 linear, 1 punch, 2 soft, 3 gate, 4 stomp */
	float smoothing; /* 0..0.95 */
};

struct vjlink_effect_audio_cfg {
	char     effect_id[64];
	struct vjlink_input_route inputs[VJLINK_IN_COUNT];
	bool     reactions_set; /* false = the effect's own reactions */
	uint32_t reaction_count;
	struct vjlink_reaction_cfg reactions[VJLINK_MAX_REACTIONS];
};

const char *vjlink_react_source_name(int source);
int vjlink_react_source_parse(const char *name); /* -1 if unknown */
const char *vjlink_route_input_name(int input);
int vjlink_route_input_parse(const char *name);  /* -1 if unknown */
const char *vjlink_react_curve_name(int curve);
int vjlink_react_curve_parse(const char *name);  /* 0 if unknown */

void vjlink_effect_audio_cfg_init(struct vjlink_effect_audio_cfg *cfg,
                                  const char *effect_id);
bool vjlink_effect_audio_cfg_is_default(const struct vjlink_effect_audio_cfg *cfg);

/* Value for a routed input: own = the input's normal value, sources =
 * current value of every source (0..1). */
float vjlink_route_value(const struct vjlink_input_route *route, float own,
                         const float sources[VJLINK_REACT_COUNT]);

/* Beat input: rewrites a beat phase (0..1, pulse at 0). With the default
 * source the phase is kept and amount scales the pulse; another source
 * becomes a pseudo phase whose pulse (1 - phase) is that source. */
float vjlink_route_beat_phase(const struct vjlink_input_route *route,
                              float phase,
                              const float sources[VJLINK_REACT_COUNT]);

/* JSON: { "inputs": { "kick": { "source": "snare", "amount": 1.2 } },
 *         "reactions": [ { "param", "on", "amount", "curve", "smoothing" } ] }
 * Only non-default inputs are written; "reactions" only when set. */
struct cJSON *vjlink_effect_audio_cfg_to_json(const struct vjlink_effect_audio_cfg *cfg);
void vjlink_effect_audio_cfg_from_json(struct vjlink_effect_audio_cfg *cfg,
                                       const char *effect_id,
                                       const struct cJSON *json);

/* Global store (audio_routing_store.c), thread safe */
void vjlink_audio_routing_set(const struct vjlink_effect_audio_cfg *cfg);
bool vjlink_audio_routing_get(const char *effect_id,
                              struct vjlink_effect_audio_cfg *out);
uint32_t vjlink_audio_routing_version(void);
struct cJSON *vjlink_audio_routing_to_json(void);
void vjlink_audio_routing_from_json(const struct cJSON *json);
void vjlink_audio_routing_clear(void);

#ifdef __cplusplus
}
#endif
