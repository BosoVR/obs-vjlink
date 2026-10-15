#include "audio_routing.h"
#include "presets/cjson/cJSON.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *const k_source_names[VJLINK_REACT_COUNT] = {
	"kick", "snare", "hat", "beat", "drop", "energy",
	"brightness", "build", "bass", "mid", "treble", "onset",
	"lowmid", "highmid", "level"
};

static const char *const k_input_names[VJLINK_IN_COUNT] = {
	"bass", "lowmid", "highmid", "treble", "kick", "snare", "hat",
	"onset", "beat", "level"
};

static const char *const k_curve_names[] = {
	"linear", "punch", "soft", "gate", "stomp"
};
#define CURVE_COUNT ((int)(sizeof(k_curve_names) / sizeof(k_curve_names[0])))

static float clampf(float v, float lo, float hi)
{
	if (!(v >= lo)) /* also catches NaN */
		return lo;
	return v > hi ? hi : v;
}

static void copy_id(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src ? src : "");
}

const char *vjlink_react_source_name(int source)
{
	if (source == VJLINK_ROUTE_DEFAULT)
		return "default";
	if (source == VJLINK_ROUTE_OFF)
		return "off";
	if (source < 0 || source >= VJLINK_REACT_COUNT)
		return "";
	return k_source_names[source];
}

int vjlink_react_source_parse(const char *name)
{
	for (int i = 0; name && i < VJLINK_REACT_COUNT; i++)
		if (strcmp(name, k_source_names[i]) == 0)
			return i;
	return -1;
}

const char *vjlink_route_input_name(int input)
{
	if (input < 0 || input >= VJLINK_IN_COUNT)
		return "";
	return k_input_names[input];
}

int vjlink_route_input_parse(const char *name)
{
	for (int i = 0; name && i < VJLINK_IN_COUNT; i++)
		if (strcmp(name, k_input_names[i]) == 0)
			return i;
	return -1;
}

const char *vjlink_react_curve_name(int curve)
{
	if (curve < 0 || curve >= CURVE_COUNT)
		return k_curve_names[0];
	return k_curve_names[curve];
}

int vjlink_react_curve_parse(const char *name)
{
	for (int i = 0; name && i < CURVE_COUNT; i++)
		if (strcmp(name, k_curve_names[i]) == 0)
			return i;
	return 0;
}

void vjlink_effect_audio_cfg_init(struct vjlink_effect_audio_cfg *cfg,
                                  const char *effect_id)
{
	memset(cfg, 0, sizeof(*cfg));
	copy_id(cfg->effect_id, sizeof(cfg->effect_id), effect_id);
	for (int i = 0; i < VJLINK_IN_COUNT; i++) {
		cfg->inputs[i].source = VJLINK_ROUTE_DEFAULT;
		cfg->inputs[i].amount = 1.0f;
	}
}

static bool route_is_default(const struct vjlink_input_route *r)
{
	return r->source == VJLINK_ROUTE_DEFAULT && fabsf(r->amount - 1.0f) < 1e-4f;
}

bool vjlink_effect_audio_cfg_is_default(const struct vjlink_effect_audio_cfg *cfg)
{
	if (cfg->reactions_set)
		return false;
	for (int i = 0; i < VJLINK_IN_COUNT; i++)
		if (!route_is_default(&cfg->inputs[i]))
			return false;
	return true;
}

static float route_source_value(int source, const float sources[VJLINK_REACT_COUNT])
{
	if (source < 0 || source >= VJLINK_REACT_COUNT || !sources)
		return 0.0f;
	return clampf(sources[source], 0.0f, 1.0f);
}

float vjlink_route_value(const struct vjlink_input_route *route, float own,
                         const float sources[VJLINK_REACT_COUNT])
{
	if (!route || route->source == VJLINK_ROUTE_DEFAULT)
		return own * (route ? route->amount : 1.0f);
	if (route->source == VJLINK_ROUTE_OFF)
		return 0.0f;
	return route_source_value(route->source, sources) * route->amount;
}

float vjlink_route_beat_phase(const struct vjlink_input_route *route,
                              float phase,
                              const float sources[VJLINK_REACT_COUNT])
{
	if (!route)
		return phase;
	if (route->source == VJLINK_ROUTE_DEFAULT) {
		if (fabsf(route->amount - 1.0f) < 1e-4f)
			return phase;
		/* Pulse (1 - phase) scaled by amount */
		return clampf(1.0f - (1.0f - phase) * route->amount, 0.0f, 0.999f);
	}
	float v = route->source == VJLINK_ROUTE_OFF ? 0.0f :
		clampf(route_source_value(route->source, sources) * route->amount,
		       0.0f, 1.0f);
	/* Rest just before the beat; the source is the pulse */
	return 0.999f * (1.0f - v);
}

cJSON *vjlink_effect_audio_cfg_to_json(const struct vjlink_effect_audio_cfg *cfg)
{
	cJSON *root = cJSON_CreateObject();
	if (!root)
		return NULL;

	cJSON *inputs = cJSON_AddObjectToObject(root, "inputs");
	for (int i = 0; inputs && i < VJLINK_IN_COUNT; i++) {
		const struct vjlink_input_route *r = &cfg->inputs[i];
		if (route_is_default(r))
			continue;
		cJSON *node = cJSON_AddObjectToObject(inputs, k_input_names[i]);
		if (!node)
			continue;
		cJSON_AddStringToObject(node, "source",
		                        vjlink_react_source_name(r->source));
		cJSON_AddNumberToObject(node, "amount", r->amount);
	}

	if (cfg->reactions_set) {
		cJSON *list = cJSON_AddArrayToObject(root, "reactions");
		for (uint32_t i = 0; list && i < cfg->reaction_count &&
		     i < VJLINK_MAX_REACTIONS; i++) {
			const struct vjlink_reaction_cfg *x = &cfg->reactions[i];
			cJSON *node = cJSON_CreateObject();
			if (!node)
				continue;
			cJSON_AddStringToObject(node, "param", x->param);
			cJSON_AddStringToObject(node, "on",
			                        vjlink_react_source_name(x->source));
			cJSON_AddNumberToObject(node, "amount", x->amount);
			cJSON_AddStringToObject(node, "curve",
			                        vjlink_react_curve_name(x->curve));
			cJSON_AddNumberToObject(node, "smoothing", x->smoothing);
			cJSON_AddItemToArray(list, node);
		}
	}
	return root;
}

static int parse_route_source(const cJSON *item)
{
	const char *s = cJSON_GetStringValue(item);
	if (!s || !*s || strcmp(s, "default") == 0)
		return VJLINK_ROUTE_DEFAULT;
	if (strcmp(s, "off") == 0 || strcmp(s, "none") == 0)
		return VJLINK_ROUTE_OFF;
	int src = vjlink_react_source_parse(s);
	return src >= 0 ? src : VJLINK_ROUTE_DEFAULT;
}

void vjlink_effect_audio_cfg_from_json(struct vjlink_effect_audio_cfg *cfg,
                                       const char *effect_id,
                                       const cJSON *json)
{
	vjlink_effect_audio_cfg_init(cfg, effect_id);
	if (!cJSON_IsObject(json))
		return;

	const cJSON *inputs = cJSON_GetObjectItemCaseSensitive(json, "inputs");
	const cJSON *node;
	cJSON_ArrayForEach(node, inputs) {
		int in = vjlink_route_input_parse(node->string);
		if (in < 0 || !cJSON_IsObject(node))
			continue;
		const cJSON *amount = cJSON_GetObjectItemCaseSensitive(node, "amount");
		cfg->inputs[in].source = parse_route_source(
			cJSON_GetObjectItemCaseSensitive(node, "source"));
		cfg->inputs[in].amount = cJSON_IsNumber(amount)
			? clampf((float)amount->valuedouble, 0.0f, VJLINK_ROUTE_AMOUNT_MAX)
			: 1.0f;
	}

	const cJSON *list = cJSON_GetObjectItemCaseSensitive(json, "reactions");
	if (!cJSON_IsArray(list))
		return;
	cfg->reactions_set = true;
	cJSON_ArrayForEach(node, list) {
		if (cfg->reaction_count >= VJLINK_MAX_REACTIONS)
			break;
		const char *param = cJSON_GetStringValue(
			cJSON_GetObjectItemCaseSensitive(node, "param"));
		int src = vjlink_react_source_parse(cJSON_GetStringValue(
			cJSON_GetObjectItemCaseSensitive(node, "on")));
		if (!param || !*param || src < 0)
			continue;
		struct vjlink_reaction_cfg *x = &cfg->reactions[cfg->reaction_count++];
		copy_id(x->param, sizeof(x->param), param);
		x->source = src;
		const cJSON *amount = cJSON_GetObjectItemCaseSensitive(node, "amount");
		x->amount = cJSON_IsNumber(amount)
			? clampf((float)amount->valuedouble, -2.0f, 2.0f) : 0.25f;
		const cJSON *curve = cJSON_GetObjectItemCaseSensitive(node, "curve");
		x->curve = cJSON_IsNumber(curve)
			? (int)clampf((float)curve->valuedouble, 0.0f, (float)(CURVE_COUNT - 1))
			: vjlink_react_curve_parse(cJSON_GetStringValue(curve));
		const cJSON *sm = cJSON_GetObjectItemCaseSensitive(node, "smoothing");
		x->smoothing = cJSON_IsNumber(sm)
			? clampf((float)sm->valuedouble, 0.0f, 0.95f) : 0.0f;
	}
}
