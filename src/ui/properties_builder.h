#pragma once

#include "rendering/effect_system.h"
#include <obs-module.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Properties Builder
 *
 * Generates OBS property controls from effect metadata JSON files.
 * Creates grouped, labeled controls with proper ranges and tooltips.
 */

/* Add effect selection dropdown grouped by category */
void vjlink_props_add_effect_list(obs_properties_t *props,
                                   const char *prop_name,
                                   const char *label);

/* Add dynamic parameters for the currently selected effect */
void vjlink_props_add_effect_params(obs_properties_t *props,
                                     const char *effect_id);

/* OBS settings key for an effect param: "ep_<effect>.<param><suffix>".
 * Keys are per effect so a value set for one effect's "speed" no longer
 * leaks into another effect with a different range. */
void vjlink_props_param_key(char *out, size_t out_size, const char *effect_id,
                            const char *param_name, const char *suffix);

/* Read the user-set param values of `entry` from OBS settings into
 * values[] (entries without a user value are left untouched). Falls back
 * to the legacy shared "ep_<param>" keys only for the effect stored in
 * settings["effect"], which is what those keys belonged to. */
void vjlink_props_read_effect_params(obs_data_t *settings,
                                     const struct vjlink_effect_entry *entry,
                                     float values[][4]);

/* Register defaults for every effect's params (per-effect keys) */
void vjlink_props_set_effect_param_defaults(obs_data_t *settings);

/* Modified callback for the "effect" list: rebuilds the parameter group
 * for the newly selected effect. */
bool vjlink_props_effect_modified(obs_properties_t *props, obs_property_t *p,
                                  obs_data_t *settings);

/* Build preset selection dropdown from loaded presets */
void vjlink_props_add_preset_list(obs_properties_t *props,
                                   const char *prop_name,
                                   const char *label);

#ifdef __cplusplus
}
#endif
