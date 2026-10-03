
#include "param_animator.h"
#include "rendering/compositor.h"
#include <util/threading.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <util/platform.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

struct vjlink_lfo {
	enum vjlink_lfo_waveform waveform;
	float frequency;      /* Hz (or cycles per beat when synced) */
	float phase_offset;   /* 0.0 - 1.0 */
	bool  sync_to_beat;
};

struct vjlink_sequencer {
	float steps[VJLINK_SEQ_MAX_STEPS];
	int   step_count;
	bool  active;
};

struct active_anim {
	int                        chain_slot;
	char                       effect_id[64];
	struct vjlink_anim_binding b;
	float                      smooth;      /* UI mapping smoothing state */
	bool                       smooth_init;
};

static struct vjlink_lfo g_lfos[VJLINK_NUM_LFOS] = {
	{VJLINK_LFO_SINE, 0.5f, 0.0f, false},
	{VJLINK_LFO_SINE, 0.5f, 0.0f, false},
	{VJLINK_LFO_SINE, 0.5f, 0.0f, false},
	{VJLINK_LFO_SINE, 0.5f, 0.0f, false},
};
static struct vjlink_sequencer g_sequencers[VJLINK_NUM_LFOS];

static pthread_mutex_t g_anim_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct active_anim g_active[VJLINK_MAX_ACTIVE_ANIMS];
static int g_active_count = 0;

/* Deterministic pseudo-random value in -1..1 for a step index */
static float hash_noise(uint32_t n)
{
	n = (n << 13) ^ n;
	n = n * (n * n * 15731u + 789221u) + 1376312589u;
	return 1.0f - (float)(n & 0x7fffffffu) / 1073741824.0f;
}

/* Waveform value in -1..1 for a phase (cycles, may exceed 1) */
static float waveform_eval(int waveform, double cycles)
{
	double whole = floor(cycles);
	float p = (float)(cycles - whole);

	switch (waveform) {
	case VJLINK_LFO_TRIANGLE:
		if (p < 0.25f) return p * 4.0f;
		if (p < 0.75f) return 2.0f - p * 4.0f;
		return p * 4.0f - 4.0f;
	case VJLINK_LFO_SAWTOOTH:
		return 2.0f * p - 1.0f;
	case VJLINK_LFO_SQUARE:
		return p < 0.5f ? 1.0f : -1.0f;
	case VJLINK_LFO_RANDOM:
		return hash_noise((uint32_t)(int64_t)whole);
	case VJLINK_LFO_SINE:
	default:
		return sinf(p * 2.0f * (float)M_PI);
	}
}

/* Clock position for an LFO: seconds * Hz, or beats * cycles-per-beat */
static double lfo_cycles(float frequency, bool sync_to_beat)
{
	struct vjlink_context *ctx = vjlink_get_context();
	if (sync_to_beat && ctx->bpm > 0.0f) {
		double beats = (double)ctx->beat_count + (double)ctx->beat_phase;
		return beats * (double)frequency;
	}
	return ctx->elapsed_time_d * (double)frequency;
}

void vjlink_animator_update(void)
{
	struct vjlink_context *ctx = vjlink_get_context();

	for (int i = 0; i < VJLINK_NUM_LFOS; i++) {
		struct vjlink_lfo *lfo = &g_lfos[i];
		double cycles = lfo_cycles(lfo->frequency, lfo->sync_to_beat) +
		                (double)lfo->phase_offset;
		float v = waveform_eval(lfo->waveform, cycles);
		ctx->lfo_values[i] = (v + 1.0f) * 0.5f; /* remap to 0..1 */
	}
}

float vjlink_lfo_get_value(int lfo_index)
{
	if (lfo_index < 0 || lfo_index >= VJLINK_NUM_LFOS)
		return 0.0f;
	return vjlink_get_context()->lfo_values[lfo_index];
}

void vjlink_lfo_set(int index, enum vjlink_lfo_waveform waveform,
                    float frequency, float phase_offset, bool sync_to_beat)
{
	if (index < 0 || index >= VJLINK_NUM_LFOS)
		return;

	g_lfos[index].waveform = waveform;
	g_lfos[index].frequency = frequency;
	g_lfos[index].phase_offset = phase_offset;
	g_lfos[index].sync_to_beat = sync_to_beat;
}

void vjlink_sequencer_set(int seq_index, const float *steps, int step_count)
{
	if (seq_index < 0 || seq_index >= VJLINK_NUM_LFOS)
		return;
	if (!steps || step_count <= 0)
		return;

	struct vjlink_sequencer *seq = &g_sequencers[seq_index];
	seq->step_count = step_count > VJLINK_SEQ_MAX_STEPS
		? VJLINK_SEQ_MAX_STEPS : step_count;
	for (int i = 0; i < seq->step_count; i++)
		seq->steps[i] = steps[i];
	seq->active = true;
}

float vjlink_sequencer_get_value(int seq_index)
{
	if (seq_index < 0 || seq_index >= VJLINK_NUM_LFOS)
		return 0.0f;

	struct vjlink_sequencer *seq = &g_sequencers[seq_index];
	if (!seq->active || seq->step_count <= 0)
		return 0.0f;

	/* One step per beat, from the shared beat counter */
	uint32_t beat = vjlink_get_context()->beat_count;
	return seq->steps[beat % (uint32_t)seq->step_count];
}

/* Normalized 0..1 source value for a binding */
static float binding_source(const struct vjlink_anim_binding *b)
{
	struct vjlink_context *ctx = vjlink_get_context();
	const char *src = b->source_type;

	if (strcmp(src, "audio_band") == 0) {
		int band = b->band_index;
		if (band < 0 || band >= VJLINK_NUM_BANDS)
			band = 0;
		return ctx->bands[band];
	}

	if (strcmp(src, "beat_env") == 0) {
		/* Decaying pulse on every beat: exp(-decay * beats since beat) */
		if (ctx->bpm <= 0.0f || ctx->beat_confidence < 0.05f)
			return 0.0f;
		float decay = b->decay_rate > 0.0f ? b->decay_rate : 4.0f;
		return expf(-decay * ctx->beat_phase);
	}

	if (strcmp(src, "lfo") == 0) {
		if (b->lfo_index >= 0 && b->lfo_index < VJLINK_NUM_LFOS)
			return ctx->lfo_values[b->lfo_index];
		double cycles = lfo_cycles(b->frequency, b->sync_to_beat);
		return (waveform_eval(b->waveform, cycles) + 1.0f) * 0.5f;
	}

	if (strcmp(src, "band_norm") == 0) {
		int band = b->band_index;
		if (band < 0 || band >= VJLINK_NUM_BANDS)
			band = 0;
		return ctx->bands_norm[band];
	}
	if (strcmp(src, "kick") == 0)
		return ctx->kick_onset;
	if (strcmp(src, "snare") == 0)
		return ctx->snare_onset;
	if (strcmp(src, "hat") == 0)
		return ctx->hat_onset;
	if (strcmp(src, "beat_pulse") == 0)
		return ctx->beat_pulse;
	if (strcmp(src, "energy") == 0)
		return ctx->energy;
	if (strcmp(src, "brightness") == 0)
		return ctx->brightness;
	if (strcmp(src, "drop") == 0)
		return ctx->drop;

	if (strcmp(src, "rms") == 0)
		return ctx->rms;

	if (strcmp(src, "sequencer") == 0)
		return vjlink_sequencer_get_value(b->lfo_index);

	return 0.0f;
}

float vjlink_animate_binding(const struct vjlink_anim_binding *b)
{
	if (!b)
		return 0.0f;

	float v = binding_source(b);
	if (b->has_range)
		return b->range_min + v * (b->range_max - b->range_min);
	return v * b->scale + b->offset;
}

/* Remove entries matching a predicate (caller holds the mutex) */
static void remove_where(bool ui, int chain_slot)
{
	for (int i = 0; i < g_active_count; i++) {
		struct active_anim *a = &g_active[i];
		bool match = a->b.ui_mapping == ui &&
		             (chain_slot < 0 || a->chain_slot == chain_slot);
		if (match) {
			g_active[i] = g_active[--g_active_count];
			i--;
		}
	}
}

void vjlink_animator_begin_bindings(void)
{
	/* Preset animations only: the user's live audio mappings stay */
	pthread_mutex_lock(&g_anim_mutex);
	remove_where(false, -1);
	pthread_mutex_unlock(&g_anim_mutex);
}

void vjlink_animator_add_binding(int chain_slot, const char *effect_id,
                                 const struct vjlink_anim_binding *b)
{
	if (!b || !effect_id || b->param_index < 0)
		return;

	pthread_mutex_lock(&g_anim_mutex);
	if (g_active_count < VJLINK_MAX_ACTIVE_ANIMS) {
		struct active_anim *a = &g_active[g_active_count++];
		a->chain_slot = chain_slot;
		strncpy(a->effect_id, effect_id, sizeof(a->effect_id) - 1);
		a->effect_id[sizeof(a->effect_id) - 1] = '\0';
		a->b = *b;
		a->b.ui_mapping = false;
		a->smooth_init = false;
	}
	pthread_mutex_unlock(&g_anim_mutex);
}

int vjlink_animator_set_ui_mappings(int chain_slot, const char *effect_id,
                                    const struct vjlink_anim_binding *list,
                                    int count)
{
	if (!effect_id)
		return 0;
	int added = 0;
	pthread_mutex_lock(&g_anim_mutex);
	remove_where(true, chain_slot);
	for (int i = 0; i < count && list; i++) {
		if (g_active_count >= VJLINK_MAX_ACTIVE_ANIMS)
			break;
		if (list[i].param_index < 0)
			continue;
		struct active_anim *a = &g_active[g_active_count++];
		memset(a, 0, sizeof(*a));
		a->chain_slot = chain_slot;
		strncpy(a->effect_id, effect_id, sizeof(a->effect_id) - 1);
		a->b = list[i];
		a->b.ui_mapping = true;
		added++;
	}
	pthread_mutex_unlock(&g_anim_mutex);
	return added;
}

void vjlink_animator_manual_value(int chain_slot, const char *param_name,
                                  float value)
{
	if (!param_name)
		return;
	pthread_mutex_lock(&g_anim_mutex);
	for (int i = 0; i < g_active_count; i++) {
		struct active_anim *a = &g_active[i];
		if (a->chain_slot != chain_slot ||
		    strcmp(a->b.param_name, param_name) != 0)
			continue;
		if (a->b.ui_mapping) {
			a->b.base = value; /* the mapping now swings around it */
		} else {
			g_active[i] = g_active[--g_active_count];
			i--;
		}
	}
	pthread_mutex_unlock(&g_anim_mutex);
}

void vjlink_animator_clear(void)
{
	vjlink_animator_begin_bindings();
}

void vjlink_animator_release_param(int chain_slot, const char *param_name)
{
	if (!param_name)
		return;

	pthread_mutex_lock(&g_anim_mutex);
	for (int i = 0; i < g_active_count; i++) {
		if (g_active[i].chain_slot == chain_slot &&
		    !g_active[i].b.ui_mapping &&
		    strcmp(g_active[i].b.param_name, param_name) == 0) {
			g_active[i] = g_active[--g_active_count];
			i--;
		}
	}
	pthread_mutex_unlock(&g_anim_mutex);
}

/* Same shaping as the Web UI's audio mappings, evaluated every frame
 * (the browser did it at 20 Hz over WebSocket, with network jitter) */
static float ui_mapping_value(struct active_anim *a, float dt)
{
	const struct vjlink_anim_binding *b = &a->b;
	float v = binding_source(b);
	if (v < 0.0f) v = 0.0f;
	if (v > 1.0f) v = 1.0f;

	float thr = b->threshold;
	if (thr > 0.0f) {
		if (v < thr) v = 0.0f;
		else if (thr < 1.0f) v = (v - thr) / (1.0f - thr);
	}
	switch (b->curve) {
	case 1: v = v * v; break;
	case 2: v = sqrtf(v); break;
	case 3: v = v > 0.5f ? 1.0f : 0.0f; break;
	case 4: v = v * v * v; break;
	default: break;
	}

	/* smoothing s per 50 ms (Web UI poll) -> frame-rate independent */
	float s = b->smoothing;
	if (s < 0.0f) s = 0.0f;
	if (s > 0.95f) s = 0.95f;
	if (!a->smooth_init) {
		a->smooth = v;
		a->smooth_init = true;
	} else if (s > 0.0f) {
		float keep = powf(s, dt / 0.05f);
		a->smooth = v + (a->smooth - v) * keep;
	} else {
		a->smooth = v;
	}

	float lo = b->range_min, hi = b->range_max;
	float out = b->base + a->smooth * (hi - lo) * b->amount;
	if (hi > lo) {
		if (out < lo) out = lo;
		if (out > hi) out = hi;
	}
	return out;
}

void vjlink_animator_apply(struct vjlink_compositor *comp)
{
	if (!comp)
		return;

	/* Frame time for UI-mapping smoothing */
	static uint64_t last_ns = 0;
	uint64_t now = os_gettime_ns();
	float dt = last_ns ? (float)((double)(now - last_ns) * 1e-9) : 0.016f;
	if (dt <= 0.0f || dt > 0.25f)
		dt = 0.016f;
	last_ns = now;

	pthread_mutex_lock(&g_anim_mutex);
	for (int i = 0; i < g_active_count; i++) {
		struct active_anim *a = &g_active[i];
		if (a->chain_slot < 0 || (uint32_t)a->chain_slot >= comp->chain_length)
			continue;

		struct vjlink_effect_node *node = &comp->chain[a->chain_slot];
		/* The preset chain may not be on the renderer yet */
		if (!node->entry || strcmp(node->effect_id, a->effect_id) != 0)
			continue;

		int pi = a->b.param_index;
		if (pi < 0 || (uint32_t)pi >= node->entry->param_count)
			continue;

		float v = a->b.ui_mapping ? ui_mapping_value(a, dt)
		                          : vjlink_animate_binding(&a->b);
		const struct vjlink_param_def *def = &node->entry->params[pi];
		if (def->max_val > def->min_val) {
			if (v < def->min_val) v = def->min_val;
			if (v > def->max_val) v = def->max_val;
		}
		node->param_values[pi][0] = v;
	}
	pthread_mutex_unlock(&g_anim_mutex);
}
