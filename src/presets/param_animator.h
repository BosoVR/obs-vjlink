#pragma once

#include "vjlink_context.h"
#include "presets/preset_manager.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Parameter Animator
 *
 * Generates time-varying values from LFOs, audio bands, beat envelopes,
 * RMS and sequencers and drives effect parameters with them. Bindings
 * come from the active preset's "animations" and are evaluated once per
 * rendered frame on the graphics thread.
 */

/* LFO waveform types */
enum vjlink_lfo_waveform {
	VJLINK_LFO_SINE = 0,
	VJLINK_LFO_TRIANGLE,
	VJLINK_LFO_SAWTOOTH,
	VJLINK_LFO_SQUARE,
	VJLINK_LFO_RANDOM,
};

/* Sequencer: list of values clocked by beats */
#define VJLINK_SEQ_MAX_STEPS 16

/* Maximum simultaneously active animation bindings */
#define VJLINK_MAX_ACTIVE_ANIMS 64

struct vjlink_compositor;

/* Update global LFOs (ctx->lfo_values) and sequencers.
 * Call once per OBS frame. Thread: graphics/tick. */
void vjlink_animator_update(void);

/* Get global LFO value (0.0 - 1.0) */
float vjlink_lfo_get_value(int lfo_index);

/* Set global LFO parameters */
void vjlink_lfo_set(int index, enum vjlink_lfo_waveform waveform,
                    float frequency, float phase_offset, bool sync_to_beat);

/* Sequencer: set step values and enable */
void vjlink_sequencer_set(int seq_index, const float *steps,
                          int step_count);
float vjlink_sequencer_get_value(int seq_index);

/* Evaluate one binding's source -> parameter value (unclamped) */
float vjlink_animate_binding(const struct vjlink_anim_binding *b);

/* Replace the active bindings with those of a preset. chain_slot maps the
 * preset node to its compositor chain slot. Thread-safe. */
void vjlink_animator_begin_bindings(void);
void vjlink_animator_add_binding(int chain_slot, const char *effect_id,
                                 const struct vjlink_anim_binding *b);

/* Remove all bindings (a non-preset chain/effect change). Thread-safe. */
void vjlink_animator_clear(void);

/* A manual param change takes over: stop animating that param.
 * Thread-safe. */
void vjlink_animator_release_param(int chain_slot, const char *param_name);

/* Live audio mappings from the Web UI for one chain slot and effect.
 * Replaces that slot's previous UI mappings (n = 0 removes them).
 * Preset changes and effect switches keep them; they only apply while
 * the slot shows effect_id. Thread-safe. Returns how many were set. */
int vjlink_animator_set_ui_mappings(int chain_slot, const char *effect_id,
                                    const struct vjlink_anim_binding *list,
                                    int count);

/* A manual value for a param (SetParam): ends preset animations of it
 * and moves the base of a UI mapping. Thread-safe. */
void vjlink_animator_manual_value(int chain_slot, const char *param_name,
                                  float value);

/* Write animated values into the compositor chain (graphics thread) */
void vjlink_animator_apply(struct vjlink_compositor *comp);

#ifdef __cplusplus
}
#endif
