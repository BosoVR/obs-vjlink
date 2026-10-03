#include "properties_builder.h"
#include "rendering/effect_system.h"
#include "presets/preset_manager.h"
#include <obs-module.h>
#include <stdio.h>
#include <string.h>

/*
 * Properties Builder
 *
 * Creates OBS UI properties from effect metadata.
 * Groups effects by category in the dropdown and generates
 * per-effect parameter sliders from JSON metadata.
 */

/* Category display order and labels */
static const struct {
	const char *id;
	const char *locale_key;
} category_order[] = {
	{"tunnel",      "VJLinkCategory.tunnel"},
	{"plasma",      "VJLinkCategory.plasma"},
	{"particles",   "VJLinkCategory.particle"},
	{"fractal",     "VJLinkCategory.fractal"},
	{"geometric",   "VJLinkCategory.geometric"},
	{"glitch",      "VJLinkCategory.glitch"},
	{"retro",       "VJLinkCategory.retro"},
	{"3d",          "VJLinkCategory.3d"},
	{"audio_viz",   "VJLinkCategory.audio_viz"},
	{"postprocess", "VJLinkCategory.postprocess"},
	{"flash",       "VJLinkCategory.flash"},
	{"claude_test", "VJLinkCategory.claude_test"},
	{"codex_test", "VJLinkCategory.codex_test"},
	{NULL, NULL}
};

void vjlink_props_add_effect_list(obs_properties_t *props,
                                   const char *prop_name,
                                   const char *label)
{
	obs_property_t *list = obs_properties_add_list(props, prop_name,
		label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	/* Empty / none option */
	obs_property_list_add_string(list,
		obs_module_text("VJLinkCompositor.EffectNone"), "");

	uint32_t count = vjlink_effect_system_get_count();

	/* Add effects grouped by category */
	for (int c = 0; category_order[c].id; c++) {
		const char *cat_id = category_order[c].id;
		const char *cat_label = obs_module_text(
			category_order[c].locale_key);

		bool has_entries = false;

		/* Check if category has any visible effects */
		for (uint32_t i = 0; i < count; i++) {
			struct vjlink_effect_entry *e =
				vjlink_effect_system_get_entry(i);
			if (e && !e->hidden && strcmp(e->category, cat_id) == 0) {
				has_entries = true;
				break;
			}
		}

		if (!has_entries)
			continue;

		/* Add separator with category name */
		char sep_label[128];
		snprintf(sep_label, sizeof(sep_label), "--- %s ---",
		         cat_label);
		obs_property_list_add_string(list, sep_label, "");

		/* Add effects in this category */
		for (uint32_t i = 0; i < count; i++) {
			struct vjlink_effect_entry *e =
				vjlink_effect_system_get_entry(i);
			if (!e || e->hidden || strcmp(e->category, cat_id) != 0)
				continue;

			/* Use localized name if available */
			char locale_key[128];
			snprintf(locale_key, sizeof(locale_key),
			         "VJLink.Effect.%s", e->id);
			const char *display = obs_module_text(locale_key);

			/* Fallback to metadata name if no locale */
			if (strcmp(display, locale_key) == 0)
				display = e->name;

			obs_property_list_add_string(list, display, e->id);
		}
	}

	/* Add uncategorized effects */
	for (uint32_t i = 0; i < count; i++) {
		struct vjlink_effect_entry *e =
			vjlink_effect_system_get_entry(i);
		if (!e || e->hidden)
			continue;

		bool found = false;
		for (int c = 0; category_order[c].id; c++) {
			if (strcmp(e->category, category_order[c].id) == 0) {
				found = true;
				break;
			}
		}

		if (!found)
			obs_property_list_add_string(list, e->name, e->id);
	}
}

void vjlink_props_param_key(char *out, size_t out_size, const char *effect_id,
                            const char *param_name, const char *suffix)
{
	snprintf(out, out_size, "ep_%s.%s%s", effect_id ? effect_id : "",
	         param_name ? param_name : "", suffix ? suffix : "");
}

/* Resolve the key holding a user value; NULL-terminated out = none */
/* Finds the stored value for one param component. Order: the
 * per-effect key ("ep_<effect>.<param>"), the legacy flat key ("ep_<param>",
 * only when it belonged to this effect), then the nested per-effect object
 * "_vjlink_values_<effect>" written by the VJLink tooling. Returns the data
 * object holding the key (or NULL) and the key in out. */
static obs_data_t *resolve_param_key(obs_data_t *settings, obs_data_t *nested,
                                     const char *effect_id, const char *param,
                                     const char *suffix, bool legacy_ok,
                                     char *out, size_t out_size)
{
	vjlink_props_param_key(out, out_size, effect_id, param, suffix);
	if (obs_data_has_user_value(settings, out))
		return settings;
	snprintf(out, out_size, "ep_%s%s", param, suffix ? suffix : "");
	if (legacy_ok && obs_data_has_user_value(settings, out))
		return settings;
	if (nested && obs_data_has_user_value(nested, out))
		return nested;
	return NULL;
}

void vjlink_props_read_effect_params(obs_data_t *settings,
                                     const struct vjlink_effect_entry *entry,
                                     float values[][4])
{
	if (!settings || !entry || !values)
		return;

	const char *stored = obs_data_get_string(settings, "effect");
	bool legacy_ok = stored && strcmp(stored, entry->id) == 0;
	char key[192];
	char nested_key[128];
	snprintf(nested_key, sizeof(nested_key), "_vjlink_values_%s", entry->id);
	obs_data_t *nested = obs_data_get_obj(settings, nested_key);
	obs_data_t *src;

	for (uint32_t i = 0; i < entry->param_count; i++) {
		const struct vjlink_param_def *p = &entry->params[i];

		switch (p->type) {
		case VJLINK_PARAM_FLOAT:
			if ((src = resolve_param_key(settings, nested, entry->id,
			                             p->name, "", legacy_ok,
			                             key, sizeof(key))))
				values[i][0] = (float)obs_data_get_double(src, key);
			break;
		case VJLINK_PARAM_INT:
			if ((src = resolve_param_key(settings, nested, entry->id,
			                             p->name, "", legacy_ok,
			                             key, sizeof(key))))
				values[i][0] = (float)obs_data_get_int(src, key);
			break;
		case VJLINK_PARAM_BOOL:
			if ((src = resolve_param_key(settings, nested, entry->id,
			                             p->name, "", legacy_ok,
			                             key, sizeof(key))))
				/* The nested object stores bools as numbers */
				values[i][0] = (src == nested
					? obs_data_get_double(src, key) > 0.5
					: obs_data_get_bool(src, key)) ? 1.0f : 0.0f;
			break;
		case VJLINK_PARAM_COLOR:
			if ((src = resolve_param_key(settings, nested, entry->id,
			                             p->name, "", legacy_ok,
			                             key, sizeof(key)))) {
				long long col = obs_data_get_int(src, key);
				values[i][0] = ((col >>  0) & 0xFF) / 255.0f;
				values[i][1] = ((col >>  8) & 0xFF) / 255.0f;
				values[i][2] = ((col >> 16) & 0xFF) / 255.0f;
				values[i][3] = ((col >> 24) & 0xFF) / 255.0f;
			}
			break;
		case VJLINK_PARAM_VEC2: {
			const char *sfx[2] = {"_x", "_y"};
			for (int c = 0; c < 2; c++) {
				if ((src = resolve_param_key(settings, nested,
				                             entry->id, p->name,
				                             sfx[c], legacy_ok,
				                             key, sizeof(key))))
					values[i][c] = (float)obs_data_get_double(src, key);
			}
			break;
		}
		case VJLINK_PARAM_VEC4: {
			const char *sfx[4] = {"_0", "_1", "_2", "_3"};
			for (int c = 0; c < 4; c++) {
				if ((src = resolve_param_key(settings, nested,
				                             entry->id, p->name,
				                             sfx[c], legacy_ok,
				                             key, sizeof(key))))
					values[i][c] = (float)obs_data_get_double(src, key);
			}
			break;
		}
		}
	}

	if (nested)
		obs_data_release(nested);
}

void vjlink_props_set_effect_param_defaults(obs_data_t *settings)
{
	uint32_t count = vjlink_effect_system_get_count();
	char key[192];

	for (uint32_t e = 0; e < count; e++) {
		struct vjlink_effect_entry *entry = vjlink_effect_system_get_entry(e);
		if (!entry || entry->hidden)
			continue;
		for (uint32_t i = 0; i < entry->param_count; i++) {
			const struct vjlink_param_def *p = &entry->params[i];
			switch (p->type) {
			case VJLINK_PARAM_INT:
				vjlink_props_param_key(key, sizeof(key), entry->id, p->name, "");
				obs_data_set_default_int(settings, key, (long long)p->default_val[0]);
				break;
			case VJLINK_PARAM_BOOL:
				vjlink_props_param_key(key, sizeof(key), entry->id, p->name, "");
				obs_data_set_default_bool(settings, key, p->default_val[0] > 0.5f);
				break;
			case VJLINK_PARAM_FLOAT:
				vjlink_props_param_key(key, sizeof(key), entry->id, p->name, "");
				obs_data_set_default_double(settings, key, (double)p->default_val[0]);
				break;
			default:
				break;
			}
		}
	}
}

bool vjlink_props_effect_modified(obs_properties_t *props, obs_property_t *p,
                                  obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	obs_properties_remove_by_name(props, "effect_params");
	vjlink_props_add_effect_params(props,
		obs_data_get_string(settings, "effect"));
	return true;
}

void vjlink_props_add_effect_params(obs_properties_t *props,
                                     const char *effect_id)
{
	if (!effect_id || !*effect_id)
		return;

	struct vjlink_effect_entry *entry =
		vjlink_effect_system_find(effect_id);
	if (!entry || entry->param_count == 0)
		return;

	/* Add a group for effect parameters */
	obs_properties_t *param_group = obs_properties_create();

	for (uint32_t i = 0; i < entry->param_count; i++) {
		struct vjlink_param_def *p = &entry->params[i];
		if (p->hidden)
			continue; /* e.g. 48 ring-text character indices */
		char prop_id[192];
		vjlink_props_param_key(prop_id, sizeof(prop_id), entry->id,
		                       p->name, "");

		switch (p->type) {
		case VJLINK_PARAM_FLOAT:
			obs_properties_add_float_slider(param_group,
				prop_id, p->label,
				p->min_val, p->max_val,
				p->step > 0 ? p->step : 0.01);
			break;

		case VJLINK_PARAM_INT:
			obs_properties_add_int_slider(param_group,
				prop_id, p->label,
				(int)p->min_val, (int)p->max_val,
				p->step > 0 ? (int)p->step : 1);
			break;

		case VJLINK_PARAM_BOOL:
			obs_properties_add_bool(param_group,
				prop_id, p->label);
			break;

		case VJLINK_PARAM_COLOR:
			obs_properties_add_color(param_group,
				prop_id, p->label);
			break;

		case VJLINK_PARAM_VEC2:
			/* Two float sliders */
			{
				char label_x[140], label_y[140];
				char id_x[192], id_y[192];
				snprintf(label_x, sizeof(label_x),
				         "%s X", p->label);
				snprintf(label_y, sizeof(label_y),
				         "%s Y", p->label);
				vjlink_props_param_key(id_x, sizeof(id_x),
				                       entry->id, p->name, "_x");
				vjlink_props_param_key(id_y, sizeof(id_y),
				                       entry->id, p->name, "_y");

				obs_properties_add_float_slider(param_group,
					id_x, label_x,
					p->min_val, p->max_val,
					p->step > 0 ? p->step : 0.01);
				obs_properties_add_float_slider(param_group,
					id_y, label_y,
					p->min_val, p->max_val,
					p->step > 0 ? p->step : 0.01);
			}
			break;

		case VJLINK_PARAM_VEC4:
			/* Four float sliders */
			{
				const char *comp_names[] = {"X", "Y", "Z", "W"};
				const char *sfx[] = {"_0", "_1", "_2", "_3"};
				for (int c = 0; c < 4; c++) {
					char id_c[192], label_c[140];
					vjlink_props_param_key(id_c, sizeof(id_c),
					                       entry->id, p->name, sfx[c]);
					snprintf(label_c, sizeof(label_c),
					         "%s %s", p->label,
					         comp_names[c]);

					obs_properties_add_float_slider(
						param_group,
						id_c, label_c,
						p->min_val, p->max_val,
						p->step > 0
						? p->step : 0.01);
				}
			}
			break;
		}
	}

	obs_properties_add_group(props, "effect_params",
		"Effect Parameters", OBS_GROUP_NORMAL, param_group);
}

void vjlink_props_add_preset_list(obs_properties_t *props,
                                   const char *prop_name,
                                   const char *label)
{
	obs_property_t *list = obs_properties_add_list(props, prop_name,
		label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	obs_property_list_add_string(list,
		obs_module_text("VJLinkCompositor.PresetNone"), "");

	uint32_t count = vjlink_preset_get_count();
	for (uint32_t i = 0; i < count; i++) {
		struct vjlink_preset *preset = vjlink_preset_get(i);
		if (preset && preset->name[0])
			obs_property_list_add_string(list,
				preset->name, preset->id);
	}
}
