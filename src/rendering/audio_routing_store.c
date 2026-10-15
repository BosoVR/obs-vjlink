#include "audio_routing.h"
#include "presets/cjson/cJSON.h"
#include <pthread.h>
#include <string.h>

/* User music routing per effect id. Written by the WebSocket thread and
 * the state loader, read by the render thread. The render thread only
 * re-reads an effect's entry when the version changed, so the lock is
 * not taken per frame. */
#define MAX_CONFIGS 256

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vjlink_effect_audio_cfg g_configs[MAX_CONFIGS];
static uint32_t g_count = 0;
static volatile uint32_t g_version = 1; /* entries start at 0 = stale */

static int find_locked(const char *effect_id)
{
	for (uint32_t i = 0; i < g_count; i++)
		if (strcmp(g_configs[i].effect_id, effect_id) == 0)
			return (int)i;
	return -1;
}

static void set_locked(const struct vjlink_effect_audio_cfg *cfg)
{
	int i = find_locked(cfg->effect_id);
	if (vjlink_effect_audio_cfg_is_default(cfg)) {
		if (i >= 0) {
			g_configs[i] = g_configs[g_count - 1];
			g_count--;
		}
		return;
	}
	if (i < 0) {
		if (g_count >= MAX_CONFIGS)
			return;
		i = (int)g_count++;
	}
	g_configs[i] = *cfg;
}

void vjlink_audio_routing_set(const struct vjlink_effect_audio_cfg *cfg)
{
	if (!cfg || !cfg->effect_id[0])
		return;
	pthread_mutex_lock(&g_lock);
	set_locked(cfg);
	g_version++;
	pthread_mutex_unlock(&g_lock);
}

bool vjlink_audio_routing_get(const char *effect_id,
                              struct vjlink_effect_audio_cfg *out)
{
	vjlink_effect_audio_cfg_init(out, effect_id);
	if (!effect_id || !*effect_id)
		return false;
	pthread_mutex_lock(&g_lock);
	int i = find_locked(effect_id);
	if (i >= 0)
		*out = g_configs[i];
	pthread_mutex_unlock(&g_lock);
	return i >= 0;
}

uint32_t vjlink_audio_routing_version(void)
{
	return g_version;
}

cJSON *vjlink_audio_routing_to_json(void)
{
	cJSON *root = cJSON_CreateObject();
	if (!root)
		return NULL;
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < g_count; i++) {
		cJSON *node = vjlink_effect_audio_cfg_to_json(&g_configs[i]);
		if (node)
			cJSON_AddItemToObject(root, g_configs[i].effect_id, node);
	}
	pthread_mutex_unlock(&g_lock);
	return root;
}

void vjlink_audio_routing_from_json(const cJSON *json)
{
	pthread_mutex_lock(&g_lock);
	g_count = 0;
	const cJSON *node;
	cJSON_ArrayForEach(node, json) {
		if (!node->string || !*node->string)
			continue;
		struct vjlink_effect_audio_cfg cfg;
		vjlink_effect_audio_cfg_from_json(&cfg, node->string, node);
		set_locked(&cfg);
	}
	g_version++;
	pthread_mutex_unlock(&g_lock);
}

void vjlink_audio_routing_clear(void)
{
	pthread_mutex_lock(&g_lock);
	g_count = 0;
	g_version++;
	pthread_mutex_unlock(&g_lock);
}
