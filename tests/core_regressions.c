#include "state/state_recovery.h"
#include "audio/manual_bpm_mailbox.h"
#include "audio/band_edges.h"
#include "rendering/band_fx_gate.h"
#include "controls/pending_param_queue.h"
#include "rendering/effect_load_guard.h"
#include "rendering/strobe_limiter.h"
#include "rendering/audio_routing.h"
#include "presets/cjson/cJSON.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition, message)                                                \
	do {                                                                      \
		if (!(condition)) {                                                \
			fprintf(stderr, "FAIL: %s\n", message);                    \
			return false;                                             \
		}                                                                 \
	} while (0)

struct fake_state_files {
	const char *primary;
	const char *backup;
	const char *temporary;
	int reads;
};

static char *fake_read(const char *path, void *opaque)
{
	struct fake_state_files *files = opaque;
	const char *value = NULL;
	files->reads++;
	if (strstr(path, ".bak"))
		value = files->backup;
	else if (strstr(path, ".tmp"))
		value = files->temporary;
	else
		value = files->primary;
	if (!value)
		return NULL;
	size_t len = strlen(value) + 1;
	char *copy = malloc(len);
	if (copy)
		memcpy(copy, value, len);
	return copy;
}

static void fake_release(char *text, void *opaque)
{
	(void)opaque;
	free(text);
}

static bool fake_apply(const char *json, void *opaque)
{
	(void)opaque;
	return strcmp(json, "valid") == 0;
}

static bool test_state_recovers_backup_after_interrupted_rotation(void)
{
	struct fake_state_files files = {NULL, "valid", "stale", 0};
	enum vjlink_state_recovery_source source =
		vjlink_state_load_recoverable("state.json", fake_read,
					      fake_release, fake_apply, &files);
	CHECK(source == VJLINK_STATE_RECOVERY_BACKUP,
	      "missing primary must recover the last valid .bak state");
	CHECK(files.reads == 2, "loader must stop after accepting the backup");

	files.primary = "corrupt";
	files.backup = "valid";
	files.temporary = NULL;
	files.reads = 0;
	source = vjlink_state_load_recoverable("state.json", fake_read,
					     fake_release, fake_apply, &files);
	CHECK(source == VJLINK_STATE_RECOVERY_BACKUP,
	      "corrupt primary must fall back to a valid .bak state");
	return true;
}

static bool test_manual_bpm_mailbox_crosses_threads_once(void)
{
	struct vjlink_manual_bpm_mailbox mailbox;
	float bpm = 0.0f;
	vjlink_manual_bpm_mailbox_init(&mailbox);
	vjlink_manual_bpm_publish(&mailbox, 137.25f);
	CHECK(vjlink_manual_bpm_consume(&mailbox, &bpm),
	      "published BPM must be consumable by the audio thread");
	CHECK(fabsf(bpm - 137.25f) < 0.01f, "mailbox must preserve BPM value");
	CHECK(!vjlink_manual_bpm_consume(&mailbox, &bpm),
	      "a manual BPM request must be consumed only once");
	return true;
}

static bool test_pending_param_preserves_chain_slot(void)
{
	struct vjlink_pending_param queue[2];
	struct vjlink_pending_param drained[2];
	int count = 0;
	CHECK(vjlink_pending_param_push(queue, &count, 2, 3, "speed", 1.75f),
	      "queue must accept a valid parameter command");
	CHECK(count == 1 && queue[0].chain_index == 3,
	      "queue must preserve the requested chain index");
	CHECK(vjlink_pending_param_drain(queue, &count, 2, drained, 2) == 1,
	      "queue must drain the queued command");
	CHECK(drained[0].chain_index == 3 && strcmp(drained[0].name, "speed") == 0,
	      "drained command must target the original chain slot");
	CHECK(count == 0, "drain must empty the queue");
	return true;
}

static bool test_strobe_limit_clamps_existing_rate(void)
{
	float requested = 0.0f;
	float effective = 0.0f;
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "flash_rate", 16.0f) - 8.0f) < 0.001f,
	      "enabling an 8 Hz limit must clamp an existing 16 Hz flash rate");
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "strobe_rate", 6.0f) - 6.0f) < 0.001f,
	      "rates already below the limit must remain unchanged");
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "speed", 16.0f) - 16.0f) < 0.001f,
	      "non-strobe parameters must remain unchanged");

	vjlink_strobe_store_requested(0.0f, "flash_rate", 30.0f,
				      &requested, &effective);
	vjlink_strobe_reapply_requested(12.0f, "flash_rate", requested,
					&effective);
	CHECK(fabsf(effective - 12.0f) < 0.001f,
	      "enabling the limiter must clamp the effective rate");
	vjlink_strobe_reapply_requested(0.0f, "flash_rate", requested,
					&effective);
	CHECK(fabsf(effective - 30.0f) < 0.001f,
	      "disabling the limiter must restore the requested full rate");
	return true;
}

static bool test_failed_effect_load_waits_for_source_change(void)
{
	CHECK(vjlink_effect_load_should_attempt(false, 0, true, 100),
	      "an effect must receive one initial compile attempt");
	CHECK(!vjlink_effect_load_should_attempt(true, 100, true, 100),
	      "a failed effect must not be recompiled every frame");
	CHECK(vjlink_effect_load_should_attempt(true, 100, true, 101),
	      "a failed effect must retry after its shader file changes");
	return true;
}

static bool near(float a, float b)
{
	return fabsf(a - b) < 1e-4f;
}

static bool test_audio_input_routing(void)
{
	float src[VJLINK_REACT_COUNT] = {0};
	src[VJLINK_REACT_SNARE] = 0.8f;
	src[VJLINK_REACT_KICK] = 1.0f;

	struct vjlink_input_route r = {VJLINK_ROUTE_DEFAULT, 1.0f};
	CHECK(near(vjlink_route_value(&r, 0.4f, src), 0.4f),
	      "a default route must pass the input's own signal unchanged");
	r.amount = 0.5f;
	CHECK(near(vjlink_route_value(&r, 0.4f, src), 0.2f),
	      "the amount must scale the input's own signal");
	r.source = VJLINK_ROUTE_OFF;
	CHECK(near(vjlink_route_value(&r, 0.4f, src), 0.0f),
	      "an input switched off must stay silent");
	r.source = VJLINK_REACT_SNARE;
	r.amount = 1.5f;
	CHECK(near(vjlink_route_value(&r, 0.4f, src), 1.2f),
	      "a rerouted input must follow its new source");

	/* Beat: phase 0 = on the beat, pulse = 1 - phase */
	struct vjlink_input_route beat = {VJLINK_ROUTE_DEFAULT, 1.0f};
	CHECK(near(vjlink_route_beat_phase(&beat, 0.3f, src), 0.3f),
	      "the default beat route must keep the beat phase");
	beat.source = VJLINK_ROUTE_OFF;
	CHECK(vjlink_route_beat_phase(&beat, 0.0f, src) > 0.99f,
	      "a beat switched off must rest (no pulse)");
	beat.source = VJLINK_REACT_KICK;
	CHECK(vjlink_route_beat_phase(&beat, 0.7f, src) < 0.001f,
	      "a beat routed to the kick must pulse on the kick");
	src[VJLINK_REACT_KICK] = 0.0f;
	CHECK(vjlink_route_beat_phase(&beat, 0.0f, src) > 0.99f,
	      "a beat routed to the kick must rest without a kick");
	return true;
}

static bool test_audio_routing_survives_save(void)
{
	struct vjlink_effect_audio_cfg cfg;
	vjlink_effect_audio_cfg_init(&cfg, "plasma_classic");
	CHECK(vjlink_effect_audio_cfg_is_default(&cfg),
	      "a new routing must be the effect's default");
	cfg.inputs[VJLINK_IN_KICK].source = VJLINK_REACT_SNARE;
	cfg.inputs[VJLINK_IN_KICK].amount = 1.5f;
	cfg.inputs[VJLINK_IN_BEAT].source = VJLINK_ROUTE_OFF;
	cfg.reactions_set = true;
	cfg.reaction_count = 1;
	snprintf(cfg.reactions[0].param, sizeof(cfg.reactions[0].param), "distortion");
	cfg.reactions[0].source = VJLINK_REACT_HAT;
	cfg.reactions[0].amount = -0.3f;
	cfg.reactions[0].curve = 1;
	cfg.reactions[0].smoothing = 0.4f;

	cJSON *json = vjlink_effect_audio_cfg_to_json(&cfg);
	char *text = cJSON_PrintUnformatted(json);
	cJSON_Delete(json);
	CHECK(text && !strstr(text, "\"bass\""),
	      "unchanged inputs must not be written");
	cJSON *parsed = cJSON_Parse(text);
	cJSON_free(text);

	struct vjlink_effect_audio_cfg back;
	vjlink_effect_audio_cfg_from_json(&back, "plasma_classic", parsed);
	cJSON_Delete(parsed);
	CHECK(back.inputs[VJLINK_IN_KICK].source == VJLINK_REACT_SNARE &&
	      near(back.inputs[VJLINK_IN_KICK].amount, 1.5f),
	      "a rerouted input must survive save and load");
	CHECK(back.inputs[VJLINK_IN_BEAT].source == VJLINK_ROUTE_OFF,
	      "an input switched off must survive save and load");
	CHECK(back.inputs[VJLINK_IN_BASS].source == VJLINK_ROUTE_DEFAULT &&
	      near(back.inputs[VJLINK_IN_BASS].amount, 1.0f),
	      "untouched inputs must load as default");
	CHECK(back.reactions_set && back.reaction_count == 1 &&
	      strcmp(back.reactions[0].param, "distortion") == 0 &&
	      back.reactions[0].source == VJLINK_REACT_HAT &&
	      near(back.reactions[0].amount, -0.3f) &&
	      back.reactions[0].curve == 1 &&
	      near(back.reactions[0].smoothing, 0.4f),
	      "edited reactions must survive save and load");

	/* No "reactions" key = the effect's own reactions; bad entries and
	 * out-of-range values must not get through */
	cJSON *partial = cJSON_Parse(
		"{\"inputs\":{\"hat\":{\"source\":\"nope\",\"amount\":99},"
		"\"bogus\":{\"source\":\"kick\"}}}");
	vjlink_effect_audio_cfg_from_json(&back, "x", partial);
	cJSON_Delete(partial);
	CHECK(!back.reactions_set,
	      "without a reactions list the effect's own reactions must stay");
	CHECK(back.inputs[VJLINK_IN_HAT].source == VJLINK_ROUTE_DEFAULT &&
	      near(back.inputs[VJLINK_IN_HAT].amount, VJLINK_ROUTE_AMOUNT_MAX),
	      "unknown sources and huge amounts must be sanitized");
	return true;
}

static bool test_band_edges_stay_ordered_and_audible(void)
{
	float out[VJLINK_BAND_EDGE_COUNT];

	/* Defaults pass through unchanged */
	vjlink_band_edges_sanitize(VJLINK_BAND_EDGES_DEFAULT, out);
	for (int i = 0; i < VJLINK_BAND_EDGE_COUNT; i++)
		CHECK(out[i] == VJLINK_BAND_EDGES_DEFAULT[i],
		      "default band edges must not change");

	/* Crossed, out-of-range and too-close edges get sorted out */
	const float messy[VJLINK_BAND_EDGE_COUNT] = { 2.0f, 500.0f, 400.0f, 401.0f, 99999.0f };
	vjlink_band_edges_sanitize(messy, out);
	CHECK(out[0] >= VJLINK_BAND_EDGE_MIN_HZ && out[4] <= VJLINK_BAND_EDGE_MAX_HZ,
	      "band edges must stay in the audible range");
	for (int i = 1; i < VJLINK_BAND_EDGE_COUNT; i++)
		CHECK(out[i] >= out[i - 1] * VJLINK_BAND_EDGE_MIN_RATIO * 0.999f,
		      "band edges must ascend with a minimum spacing");

	/* Everything pushed against the top still leaves four bands */
	const float top[VJLINK_BAND_EDGE_COUNT] = { 20000.0f, 20000.0f, 20000.0f, 20000.0f, 20000.0f };
	vjlink_band_edges_sanitize(top, out);
	CHECK(out[4] <= VJLINK_BAND_EDGE_MAX_HZ && out[0] < out[1] && out[3] < out[4],
	      "edges crowded at the top must still form four bands");

	/* NaN falls back to the defaults */
	const float bad[VJLINK_BAND_EDGE_COUNT] = { 20.0f, NAN, 900.0f, 4000.0f, 12000.0f };
	vjlink_band_edges_sanitize(bad, out);
	CHECK(out[1] == VJLINK_BAND_EDGES_DEFAULT[1], "NaN edges must fall back to defaults");

	/* Bins: defaults at 48 kHz match the old fixed ranges, never overlap */
	int lo[4], hi[4];
	vjlink_band_edges_to_bins(VJLINK_BAND_EDGES_DEFAULT, 48000.0f, 2048, lo, hi);
	CHECK(lo[0] == 1 && hi[0] == 9 && lo[1] == 10 && hi[3] == 511,
	      "default edges must map to the expected FFT bins");
	for (int b = 1; b < 4; b++)
		CHECK(lo[b] > hi[b - 1] && hi[b] >= lo[b], "band bins must not overlap");
	/* Moving the bass edge up moves the bins with it */
	const float wide_bass[VJLINK_BAND_EDGE_COUNT] = { 20.0f, 400.0f, 984.0f, 3984.0f, 12000.0f };
	int lo2[4], hi2[4];
	vjlink_band_edges_to_bins(wide_bass, 48000.0f, 2048, lo2, hi2);
	CHECK(hi2[0] > hi[0] && lo2[1] == hi2[0] + 1, "a higher bass edge must widen the bass band");
	return true;
}

static bool test_spectrum_bars_each_read_their_own_frequency(void)
{
	/* Magnitude = bin index, so a bar's value tells which frequency it read */
	static float mags[1025];
	for (int k = 0; k < 1025; k++)
		mags[k] = (float)k;

	float prev = -1.0f;
	for (int b = 0; b < 64; b++) {
		float v = vjlink_spectrum_bar_magnitude(mags, 1024, b, 64);
		CHECK(v > prev, "every spectrum bar must read a higher frequency than the one before");
		prev = v;
	}

	/* A wide bar still shows the loudest bin of its range */
	for (int k = 0; k < 1025; k++)
		mags[k] = 0.0f;
	mags[300] = 0.9f;
	float hit = 0.0f;
	for (int b = 0; b < 64; b++) {
		float v = vjlink_spectrum_bar_magnitude(mags, 1024, b, 64);
		if (v > hit)
			hit = v;
	}
	CHECK(hit > 0.89f, "a peak inside a wide bar must not be lost");
	CHECK(vjlink_spectrum_bar_magnitude(NULL, 1024, 0, 64) == 0.0f &&
	      vjlink_spectrum_bar_magnitude(mags, 1024, 64, 64) == 0.0f,
	      "invalid spectrum bar requests must return 0");
	return true;
}

static bool test_band_fx_master_mute_solo_and_test_fire(void)
{
	/* Everything open: every band may fire */
	for (int b = 0; b < 4; b++)
		CHECK(vjlink_band_fx_allowed(true, 0, VJLINK_BAND_FX_NO_SOLO, b),
		      "with master on, nothing muted and no solo every band fires");
	CHECK(!vjlink_band_fx_allowed(false, 0, VJLINK_BAND_FX_NO_SOLO, 2),
	      "master off must stop every band");
	CHECK(!vjlink_band_fx_allowed(true, 1u << 1, VJLINK_BAND_FX_NO_SOLO, 1) &&
	      vjlink_band_fx_allowed(true, 1u << 1, VJLINK_BAND_FX_NO_SOLO, 0),
	      "mute must only silence its own band");
	CHECK(vjlink_band_fx_allowed(true, 0, 3, 3) && !vjlink_band_fx_allowed(true, 0, 3, 0),
	      "solo must leave only the solo band");
	CHECK(!vjlink_band_fx_allowed(true, 1u << 3, 3, 3),
	      "a muted solo band stays silent");

	/* Target: music only when allowed, a test fire always */
	CHECK(vjlink_band_fx_target(0.6f, true, false, 1.0f) == 0.6f, "allowed band follows the music");
	CHECK(vjlink_band_fx_target(0.6f, false, false, 1.0f) == 0.0f, "gated band aims for 0");
	CHECK(vjlink_band_fx_target(0.0f, false, true, 0.8f) == 0.8f, "test fire uses the band intensity");
	CHECK(vjlink_band_fx_target(0.0f, true, true, 2.0f) == 1.0f, "test fire is capped at 1");
	return true;
}

static bool test_band_fx_fades_with_its_trigger(void)
{
	/* glitch_basic ignores band_activation for its look: drawn at full
	 * strength it stayed on through the whole release tail */
	CHECK(vjlink_band_fx_opacity(0.0f, false) == 0.0f, "no trigger, nothing drawn");
	CHECK(vjlink_band_fx_opacity(0.01f, false) == 0.0f, "the last tail percent is not drawn");
	CHECK(vjlink_band_fx_opacity(0.25f, false) == 0.5f, "half way down the tail it is half visible");
	CHECK(vjlink_band_fx_opacity(0.8f, false) == 1.0f, "a real hit shows the effect fully");
	CHECK(vjlink_band_fx_opacity(0.0f, true) == 1.0f, "continuous visuals stay on");
	volatile float zero = 0.0f;
	CHECK(vjlink_band_fx_opacity(zero / zero, false) == 0.0f, "NaN draws nothing");
	return true;
}

int main(void)
{
	if (!test_state_recovers_backup_after_interrupted_rotation() ||
	    !test_manual_bpm_mailbox_crosses_threads_once() ||
	    !test_pending_param_preserves_chain_slot() ||
	    !test_strobe_limit_clamps_existing_rate() ||
	    !test_failed_effect_load_waits_for_source_change() ||
	    !test_audio_input_routing() ||
	    !test_audio_routing_survives_save() ||
	    !test_band_edges_stay_ordered_and_audible() ||
	    !test_spectrum_bars_each_read_their_own_frequency() ||
	    !test_band_fx_master_mute_solo_and_test_fire() ||
	    !test_band_fx_fades_with_its_trigger())
		return 1;
	puts("All core regression tests passed.");
	return 0;
}
