
#include "param_animator.h"
#include "rendering/compositor.h"
#include <util/threading.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>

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

void vjlink_animator_begin_bindings(void)
{
	pthread_mutex_lock(&g_anim_mutex);
	g_active_count = 0;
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
		    strcmp(g_active[i].b.param_name, param_name) == 0) {
			g_active[i] = g_active[--g_active_count];
			i--;
		}
	}
	pthread_mutex_unlock(&g_anim_mutex);
}

void vjlink_animator_apply(struct vjlink_compositor *comp)
{
	if (!comp)
		return;

	pthread_mutex_lock(&g_anim_mutex);
	for (int i = 0; i < g_active_count; i++) {
		const struct active_anim *a = &g_active[i];
		if (a->chain_slot < 0 || (uint32_t)a->chain_slot >= comp->chain_length)
			continue;

		struct vjlink_effect_node *node = &comp->chain[a->chain_slot];
		/* The preset chain may not be on the renderer yet */
		if (!node->entry || strcmp(node->effect_id, a->effect_id) != 0)
			continue;

		int pi = a->b.param_index;
		if (pi < 0 || (uint32_t)pi >= node->entry->param_count)
			continue;

		float v = vjlink_animate_binding(&a->b);
		const struct vjlink_param_def *def = &node->entry->params[pi];
		if (def->max_val > def->min_val) {
			if (v < def->min_val) v = def->min_val;
			if (v > def->max_val) v = def->max_val;
		}
		node->param_values[pi][0] = v;
	}
	pthread_mutex_unlock(&g_anim_mutex);
}
