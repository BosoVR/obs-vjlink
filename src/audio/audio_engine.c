
#include "audio_engine.h"
#include "bpm_detector.h"
#include "kiss_fft.h"
#include "band_edges.h"
#include "../vjlink_context.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <obs-module.h>
#include <util/platform.h>

/* Band bin ranges for 48kHz sample rate, 2048-point FFT (23.4Hz per bin) */
#define BAND_BASS_START     1
#define BAND_BASS_END       10   /* 23-234Hz */
#define BAND_LOWMID_START   11
#define BAND_LOWMID_END     42   /* 234-984Hz */
#define BAND_HIGHMID_START  43
#define BAND_HIGHMID_END    170  /* 984-3984Hz */
#define BAND_TREBLE_START   171
#define BAND_TREBLE_END     512  /* 3984-12kHz */

/* Per-band gain compensation.
 * Bass has 10 bins, Treble has 342 bins - RMS averaging suppresses
 * bands with many bins. Additionally, music naturally has less
 * high-frequency energy (pink noise roll-off ~3dB/octave).
 * These gains equalize the bands for typical music. */
#define GAIN_BASS     1.0f
#define GAIN_LOWMID   1.5f
#define GAIN_HIGHMID  2.8f
#define GAIN_TREBLE   5.0f

/* Chronotensity parameters (AudioLink-inspired cumulative energy) */
#define CHRONO_RISE_RATE   0.15f   /* how fast chronotensity rises on energy */
#define CHRONO_DECAY_RATE  0.992f  /* slow decay in silence */
#define CHRONO_MAX         10.0f   /* max accumulation before wrapping */

struct vjlink_audio_engine {
	/* FFT state */
	kiss_fft_cfg     fft_cfg;
	kiss_fft_cpx     fft_input[VJLINK_FFT_SIZE];
	kiss_fft_cpx     fft_output[VJLINK_FFT_SIZE];
	float            fft_magnitudes[VJLINK_FFT_SIZE / 2 + 1];

	/* Hann window (precomputed) */
	float            window[VJLINK_FFT_SIZE];

	/* Ring buffer for incoming PCM samples */
	float            pcm_ring[VJLINK_FFT_SIZE];
	uint32_t         pcm_write_pos;
	uint32_t         pcm_samples_since_fft;

	/* Smoothed band values */
	float            bands_smoothed[VJLINK_NUM_BANDS];
	float            bands_raw[VJLINK_NUM_BANDS];
	float            bands_peak[VJLINK_NUM_BANDS];
	float            chronotensity[VJLINK_NUM_BANDS];
	float            onset_strength;
	float            rms;

	/* BPM detector */
	struct vjlink_bpm_detector *bpm;
	bool             bpm_enabled;

	/* Per-band user gains from filter properties (default 1.0) */
	float            user_band_gains[VJLINK_NUM_BANDS];

	/* Sample rate */
	uint32_t         sample_rate;

	/* Analysis rate measurement */
	uint64_t         hop_window_start_ns;
	uint32_t         hop_window_count;

	/* Band bin ranges for the actual sample rate (were fixed for 48 kHz,
	 * so at 44.1 kHz every band sat ~9 % too high) */
	int              band_lo[VJLINK_NUM_BANDS];
	int              band_hi[VJLINK_NUM_BANDS];
	long             band_edges_version; /* ctx version the bins were built for */
	float            hop_dt;            /* seconds per analysis hop */

	/* Auto-level: per-band dynamic range tracking */
	bool             level_init;
	float            level_floor[VJLINK_NUM_BANDS];
	float            level_peak[VJLINK_NUM_BANDS];
	float            norm_smoothed[VJLINK_NUM_BANDS];
	float            norm_raw[VJLINK_NUM_BANDS];

	/* Adaptive onsets (kick, snare, hat): running mean/variance of the
	 * transient signal and refractory timers */
	float            onset_mean[3];
	float            onset_var[3];
	float            onset_prev[3];
	float            onset_hold[3];

	/* Beat gate (see apply_beat_gate) */
	float            kick_age;          /* seconds since the last kick */
	bool             beat_held;         /* beat output is holding */
	float            held_phase;        /* phase the held beat runs out on */

	/* Energy / drop tracking */
	float            loud_fast, loud_slow, loud_peak;
	float            bass_fast, bass_slow;
	float            breakdown_time;    /* seconds the bass has been low */
	float            breakdown_level;   /* bass level before the breakdown */
	bool             drop_armed;
	float            brightness;

	/* History buffer (for audio texture row 3) */
	float            band_history[VJLINK_AUDIO_TEX_WIDTH][VJLINK_NUM_BANDS];
	uint32_t         history_write_pos;
};

static void compute_hann_window(float *window, int size)
{
	for (int i = 0; i < size; i++) {
		window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * i / (size - 1)));
	}
}

static float compute_band_energy(const float *magnitudes, int start, int end)
{
	float sum = 0.0f;
	int count = end - start + 1;
	for (int i = start; i <= end; i++) {
		sum += magnitudes[i] * magnitudes[i]; /* power */
	}
	return sqrtf(sum / count); /* RMS of magnitudes */
}

static float db_to_normalized(float rms_val)
{
	if (rms_val < 1e-10f)
		return 0.0f;
	float db = 20.0f * log10f(rms_val);
	/* Map -60dB..0dB to 0.0..1.0 */
	float normalized = (db + 60.0f) / 60.0f;
	if (normalized < 0.0f) normalized = 0.0f;
	if (normalized > 1.0f) normalized = 1.0f;
	return normalized;
}

/* Re-map the band FFT bins when the crossovers in the context changed
 * (SetBandEdges). Runs on the audio thread; the context array is written
 * whole before its version is bumped, and a torn read is re-done on the
 * next hop because the version is read before the array. */
static void update_band_bins(struct vjlink_audio_engine *engine, bool force)
{
	struct vjlink_context *ctx = vjlink_get_context();
	long version = ctx->band_edges_version;
	if (!force && version == engine->band_edges_version)
		return;
	float edges[VJLINK_BAND_EDGE_COUNT];
	for (int k = 0; k < VJLINK_BAND_EDGE_COUNT; k++)
		edges[k] = ctx->band_edges_hz[k];
	vjlink_band_edges_sanitize(edges, edges);
	float sr = engine->sample_rate ? (float)engine->sample_rate : 48000.0f;
	vjlink_band_edges_to_bins(edges, sr, VJLINK_FFT_SIZE,
	                          engine->band_lo, engine->band_hi);
	engine->band_edges_version = version;
}

struct vjlink_audio_engine *vjlink_audio_engine_create(uint32_t sample_rate)
{
	struct vjlink_audio_engine *engine = calloc(1, sizeof(*engine));
	if (!engine)
		return NULL;

	engine->sample_rate = sample_rate;
	engine->bpm_enabled = true;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++)
		engine->user_band_gains[i] = 1.0f;

	/* Initialize FFT */
	engine->fft_cfg = kiss_fft_alloc(VJLINK_FFT_SIZE, 0, NULL, NULL);
	if (!engine->fft_cfg) {
		free(engine);
		return NULL;
	}

	/* Precompute Hann window */
	compute_hann_window(engine->window, VJLINK_FFT_SIZE);

	/* Band edges in Hz (user-adjustable crossovers) -> FFT bins for this
	 * sample rate */
	{
		float sr = sample_rate > 0 ? (float)sample_rate : 48000.0f;
		update_band_bins(engine, true);
		engine->hop_dt = (float)VJLINK_FFT_HOP / sr;
	}

	/* No kick yet: the beat starts closed */
	engine->kick_age = 1000.0f;
	engine->beat_held = true;
	engine->held_phase = 0.999f;

	/* Create BPM detector */
	engine->bpm = vjlink_bpm_detector_create(sample_rate);

	blog(LOG_INFO, "[VJLink] Audio engine created (sample rate: %u)", sample_rate);
	return engine;
}

void vjlink_audio_engine_destroy(struct vjlink_audio_engine *engine)
{
	if (!engine)
		return;

	struct vjlink_context *ctx = vjlink_get_context();
	if (ctx->audio_owner == engine)
		ctx->audio_owner = NULL;

	if (engine->bpm)
		vjlink_bpm_detector_destroy(engine->bpm);

	if (engine->fft_cfg)
		kiss_fft_free(engine->fft_cfg);

	free(engine);
}

static void run_fft(struct vjlink_audio_engine *engine)
{
	/* Apply Hann window and copy to FFT input */
	uint32_t read_pos = engine->pcm_write_pos;
	for (int i = 0; i < VJLINK_FFT_SIZE; i++) {
		uint32_t idx = (read_pos + i) % VJLINK_FFT_SIZE;
		engine->fft_input[i].r = engine->pcm_ring[idx] * engine->window[i];
		engine->fft_input[i].i = 0.0f;
	}

	/* Run FFT */
	kiss_fft(engine->fft_cfg, engine->fft_input, engine->fft_output);

	/* Compute magnitudes */
	int half = VJLINK_FFT_SIZE / 2;
	for (int i = 0; i <= half; i++) {
		float re = engine->fft_output[i].r;
		float im = engine->fft_output[i].i;
		engine->fft_magnitudes[i] = sqrtf(re * re + im * im) / half;
	}
}

static float compute_band_peak(const float *magnitudes, int start, int end)
{
	float peak = 0.0f;
	for (int i = start; i <= end; i++) {
		if (magnitudes[i] > peak)
			peak = magnitudes[i];
	}
	return peak;
}

static inline float clampf_audio(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static void extract_bands(struct vjlink_audio_engine *engine)
{
	float raw[VJLINK_NUM_BANDS];
	static const float band_gains[VJLINK_NUM_BANDS] = {
		GAIN_BASS, GAIN_LOWMID, GAIN_HIGHMID, GAIN_TREBLE
	};

	/* Use combination of RMS energy + peak for better reactivity.
	 * RMS gives overall energy, peak catches transients.
	 * Mix: 60% RMS + 40% peak for more responsive display. */
	float rms_vals[VJLINK_NUM_BANDS];
	float peak_vals[VJLINK_NUM_BANDS];
	float level_in[VJLINK_NUM_BANDS];

	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		rms_vals[i] = compute_band_energy(engine->fft_magnitudes,
			engine->band_lo[i], engine->band_hi[i]);
		peak_vals[i] = compute_band_peak(engine->fft_magnitudes,
			engine->band_lo[i], engine->band_hi[i]);
	}

	/* Mix RMS and peak, apply per-band gain + user sensitivity */
	struct vjlink_context *ctx = vjlink_get_context();
	float master_gain = ctx->audio_master_gain;
	if (master_gain < 0.01f)
		master_gain = 0.01f;
	if (master_gain > 5.0f)
		master_gain = 5.0f;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		float mixed = rms_vals[i] * 0.6f + peak_vals[i] * 0.4f;
		float user_gain = engine->user_band_gains[i];
		if (user_gain < 0.0f)
			user_gain = 0.0f;
		if (user_gain > 4.0f)
			user_gain = 4.0f;
		mixed *= band_gains[i] * master_gain * user_gain;
		/* Band sensitivity 0..5 (0 mutes the band) */
		float sens = ctx->band_sensitivity[i];
		if (sens < 0.0f)
			sens = 0.0f;
		if (sens > 5.0f)
			sens = 5.0f;
		level_in[i] = db_to_normalized(mixed); /* before sensitivity */
		mixed *= sens;
		raw[i] = db_to_normalized(mixed);
	}

	/* Store truly raw values (no smoothing) */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++)
		engine->bands_raw[i] = raw[i];

	/* Smooth with user-tunable AudioLink-style attack/release. */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		float attack = ctx->audio_attack_rate;
		float fall = ctx->audio_release_rate;
		if (attack < 0.01f)
			attack = 0.01f;
		if (attack > 1.0f)
			attack = 1.0f;
		if (fall < 0.01f)
			fall = 0.01f;
		if (fall > 0.80f)
			fall = 0.80f;
		float rate = (raw[i] > engine->bands_smoothed[i])
			? attack : fall;
		engine->bands_smoothed[i] += rate * (raw[i] - engine->bands_smoothed[i]);

		/* Peak hold with slow decay */
		if (engine->bands_smoothed[i] > engine->bands_peak[i])
			engine->bands_peak[i] = engine->bands_smoothed[i];
		else {
			float decay = ctx->peak_decay_rate;
			if (decay < 0.80f) decay = 0.80f;
			if (decay > 0.9999f) decay = 0.9999f;
			engine->bands_peak[i] *= decay;
		}
	}

	/* Auto-level: each band is measured against its own recent dynamic
	 * range (fast-attack/8 s-release peak, quick-fall/6 s-rise floor).
	 * Effects then react the same to a quiet stream and a loud club mix,
	 * and a band that is always loud (e.g. a constant bass) still
	 * pulses. Sensitivity scales the result (1 = neutral). */
	{
		float dt = engine->hop_dt > 0.0f ? engine->hop_dt : 0.0107f;
		float rel_peak = 1.0f - expf(-dt / 8.0f);
		float fall_floor = 1.0f - expf(-dt / 0.5f);
		float rise_floor = 1.0f - expf(-dt / 6.0f);
		if (!engine->level_init) {
			for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
				engine->level_peak[i] = level_in[i];
				engine->level_floor[i] = level_in[i] * 0.5f;
			}
			engine->level_init = true;
		}
		float attack = clampf_audio(ctx->audio_attack_rate, 0.01f, 1.0f);
		float fall = clampf_audio(ctx->audio_release_rate, 0.01f, 0.80f);
		for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
			float v = level_in[i];
			float *pk = &engine->level_peak[i];
			float *fl = &engine->level_floor[i];
			if (v > *pk) *pk = v;
			else *pk += (v - *pk) * rel_peak;
			*fl += (v - *fl) * (v < *fl ? fall_floor : rise_floor);
			float span = *pk - *fl;
			if (span < 0.12f) span = 0.12f; /* no noise amplification */
			float n = (v - *fl) / span;
			n = clampf_audio(n, 0.0f, 1.0f);
			/* Fade out towards silence (below about -55 dB) */
			if (v < 0.08f) n *= v / 0.08f;
			float sens = clampf_audio(ctx->band_sensitivity[i], 0.0f, 5.0f);
			n = clampf_audio(n * sens, 0.0f, 1.0f);
			engine->norm_raw[i] = n;
			float rate = n > engine->norm_smoothed[i] ? attack : fall;
			engine->norm_smoothed[i] += rate * (n - engine->norm_smoothed[i]);
		}
	}

	/* Chronotensity: cumulative energy that rises on beats, decays in silence
	 * Inspired by VRChat AudioLink's chronotensity feature.
	 * Great for effects that want "accumulated beat energy" rather than instant. */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		float energy = engine->bands_smoothed[i];
		engine->chronotensity[i] *= CHRONO_DECAY_RATE;
		engine->chronotensity[i] += energy * CHRONO_RISE_RATE;
		if (engine->chronotensity[i] > CHRONO_MAX)
			engine->chronotensity[i] -= CHRONO_MAX; /* wrap */
	}

	/* Per-band onset detection (kick = bass, snare = low+high mid,
	 * hat = treble). The transient signal is how far the band jumps
	 * above its smoothed level. The threshold adapts to the track: running
	 * mean + 1.5 standard deviations over ~1 s, plus the user threshold.
	 * A fixed threshold either fired constantly in dense mixes or never
	 * in quiet ones. A short refractory time stops double triggers. */
	{
		float dt = engine->hop_dt > 0.0f ? engine->hop_dt : 0.0107f;
		float alpha = 1.0f - expf(-dt / 1.0f);
		engine->kick_age += dt;
		float diff[3] = {
			raw[VJLINK_BAND_BASS] - engine->bands_smoothed[VJLINK_BAND_BASS],
			((raw[VJLINK_BAND_LOWMID] + raw[VJLINK_BAND_HIGHMID]) -
			 (engine->bands_smoothed[VJLINK_BAND_LOWMID] +
			  engine->bands_smoothed[VJLINK_BAND_HIGHMID])) * 0.5f,
			raw[VJLINK_BAND_TREBLE] - engine->bands_smoothed[VJLINK_BAND_TREBLE],
		};
		float user_thr[3] = {
			clampf_audio(ctx->kick_onset_threshold, 0.0f, 1.0f),
			clampf_audio(ctx->snare_onset_threshold, 0.0f, 1.0f),
			clampf_audio(ctx->hat_onset_threshold, 0.0f, 1.0f),
		};
		static const float refractory[3] = {0.12f, 0.10f, 0.06f};
		static const float decay[3] = {0.78f, 0.72f, 0.65f};
		volatile float *out[3] = {
			&ctx->kick_onset, &ctx->snare_onset, &ctx->hat_onset
		};
		float boost = clampf_audio(ctx->onset_boost, 0.1f, 4.0f);

		for (int k = 0; k < 3; k++) {
			float d = diff[k] > 0.0f ? diff[k] : 0.0f;
			float mean = engine->onset_mean[k];
			float var = engine->onset_var[k];
			float thr = mean + 1.5f * sqrtf(var) + user_thr[k] * 0.5f;
			if (thr < 0.02f)
				thr = 0.02f;
			/* A kick must be a bass event: broadband noise (hats,
			 * claps) also lifts the bass band a little, which
			 * fired fake kicks in breakdowns */
			bool shape_ok = k != 0 || d > 0.6f * (diff[2] > 0.0f ? diff[2] : 0.0f);
			/* ...and loud for this band: within ~15 dB of its recent
			 * peak. Leakage into a silent band (bass in a breakdown)
			 * is a big relative jump but no real hit. */
			float lvl = k == 0 ? level_in[0] :
			            k == 1 ? (level_in[1] + level_in[2]) * 0.5f :
			                     level_in[3];
			float pk = k == 0 ? engine->level_peak[0] :
			           k == 1 ? (engine->level_peak[1] + engine->level_peak[2]) * 0.5f :
			                    engine->level_peak[3];
			if (lvl < pk - 0.25f)
				shape_ok = false;

			float hit = 0.0f;
			engine->onset_hold[k] -= dt;
			/* Fire on the rising edge above the adaptive threshold */
			if (shape_ok && d > thr && d > engine->onset_prev[k] &&
			    engine->onset_hold[k] <= 0.0f) {
				hit = clampf_audio((d - thr) / (thr + 0.02f) * 0.6f +
				                   0.4f, 0.0f, 1.0f);
				hit = clampf_audio(hit * boost, 0.0f, 1.0f);
				engine->onset_hold[k] = refractory[k];
			}
			engine->onset_prev[k] = d;
			if (k == 0 && hit > 0.0f)
				engine->kick_age = 0.0f;

			/* Update the statistics after the decision */
			float delta = d - mean;
			engine->onset_mean[k] = mean + alpha * delta;
			engine->onset_var[k] = (1.0f - alpha) * (var + alpha * delta * delta);

			float decayed = *out[k] * decay[k];
			*out[k] = decayed > hit ? decayed : hit;
		}
	}

	/* Energy, build-up/breakdown trend and drop detection.
	 * loudness = weighted band level (volume dependent on purpose: a drop
	 * is a change in level). The fast/slow comparison gives the trend; a
	 * bass breakdown of at least 1.5 s followed by the bass coming back
	 * fires "drop". */
	{
		float dt = engine->hop_dt > 0.0f ? engine->hop_dt : 0.0107f;
		float loud = level_in[0] * 0.35f + level_in[1] * 0.25f +
		             level_in[2] * 0.22f + level_in[3] * 0.18f;
		float a_fast = 1.0f - expf(-dt / 0.4f);
		float a_slow = 1.0f - expf(-dt / 6.0f);
		engine->loud_fast += (loud - engine->loud_fast) * a_fast;
		engine->loud_slow += (loud - engine->loud_slow) * a_slow;
		if (engine->loud_fast > engine->loud_peak)
			engine->loud_peak = engine->loud_fast;
		else
			engine->loud_peak += (engine->loud_fast - engine->loud_peak) *
			                     (1.0f - expf(-dt / 20.0f));

		float peak = engine->loud_peak > 0.1f ? engine->loud_peak : 0.1f;
		ctx->energy = clampf_audio(engine->loud_fast / peak, 0.0f, 1.0f);
		float trend = clampf_audio((engine->loud_fast - engine->loud_slow) * 8.0f,
		                           -1.0f, 1.0f);
		ctx->energy_trend += (trend - ctx->energy_trend) *
		                     (1.0f - expf(-dt / 0.3f));

		float bass = level_in[VJLINK_BAND_BASS];
		engine->bass_fast += (bass - engine->bass_fast) * a_fast;
		engine->bass_slow += (bass - engine->bass_slow) * a_slow;
		if (!engine->drop_armed) {
			if (engine->bass_fast < engine->bass_slow - 0.10f &&
			    engine->bass_slow > 0.12f) {
				if (engine->breakdown_time == 0.0f)
					engine->breakdown_level = engine->bass_slow;
				engine->breakdown_time += dt;
				if (engine->breakdown_time >= 1.5f)
					engine->drop_armed = true;
			} else {
				engine->breakdown_time = 0.0f;
			}
		} else {
			engine->breakdown_time += dt;
			if (engine->breakdown_time > 45.0f) {
				/* Long ambient part: forget it */
				engine->drop_armed = false;
				engine->breakdown_time = 0.0f;
			} else if (engine->bass_fast >= engine->breakdown_level - 0.08f ||
			           (bass >= engine->breakdown_level - 0.04f &&
			            ctx->kick_onset > 0.5f)) {
				ctx->drop = 1.0f;
				engine->drop_armed = false;
				engine->breakdown_time = 0.0f;
				blog(LOG_DEBUG, "[VJLink] Drop detected");
			}
		}
		ctx->drop *= expf(-dt / 1.5f);

		/* Brightness: spectral centroid on a log scale 200 Hz..8 kHz */
		int half = VJLINK_FFT_SIZE / 2;
		float sum = 0.0f, wsum = 0.0f;
		for (int i = 1; i <= half; i++) {
			sum += engine->fft_magnitudes[i];
			wsum += engine->fft_magnitudes[i] * (float)i;
		}
		if (sum > 1e-6f) {
			float sr = (float)(engine->sample_rate ? engine->sample_rate : 48000);
			float hz = (wsum / sum) * sr / VJLINK_FFT_SIZE;
			if (hz < 1.0f) hz = 1.0f;
			float b = clampf_audio(log2f(hz / 200.0f) / log2f(40.0f),
			                       0.0f, 1.0f);
			engine->brightness += (b - engine->brightness) *
			                      (1.0f - expf(-dt / 0.3f));
		}
		ctx->brightness = engine->brightness;
	}
}

/* Beat gate. The BPM detector's PLL is a flywheel: it keeps the grid
 * running through breakdowns and silence (any hat or pad counts as an
 * onset), so beat-synced effects kept pulsing without music. The beat
 * output only runs while kicks keep coming: after beat_gate_beats beats
 * without a kick it finishes the current beat and holds just before the
 * next one (phase ~1 = every phase-based pulse at rest). The next kick
 * hands back to the PLL, which is locked onto that kick. The PLL itself
 * keeps running underneath so the tempo is not lost. */
static float apply_beat_gate(struct vjlink_audio_engine *engine,
                             struct vjlink_context *ctx,
                             float out_phase, float pll_phase)
{
	float gate_beats = ctx->beat_gate_beats;
	float period = ctx->bpm > 1.0f ? 60.0f / ctx->bpm : 0.5f;
	bool open = gate_beats <= 0.0f ||
	            engine->kick_age <= gate_beats * period + 0.15f;
	if (ctx->bpm <= 0.0f)
		open = false;

	if (open) {
		engine->beat_held = false;
		ctx->beat_active = 1.0f;
		return pll_phase;
	}

	if (!engine->beat_held) {
		engine->beat_held = true;
		engine->held_phase = out_phase;
	}
	ctx->beat_active = 0.0f;
	float dt = engine->hop_dt > 0.0f ? engine->hop_dt : 0.0107f;
	engine->held_phase += dt / period;
	if (engine->held_phase > 0.999f)
		engine->held_phase = 0.999f;
	return engine->held_phase;
}

static void write_audio_texture(struct vjlink_audio_engine *engine)
{
	struct vjlink_context *ctx = vjlink_get_context();
	long write_idx = ctx->audio_write_idx;
	float *buf = ctx->audio_cpu_buffer[write_idx];
	int w = VJLINK_AUDIO_TEX_WIDTH;

	/* Clear buffer */
	memset(buf, 0, VJLINK_AUDIO_TEX_PIXELS * 4 * sizeof(float));

	int half = VJLINK_FFT_SIZE / 2;

	/* Row 0: FFT spectrum (first 512 bins, R channel = magnitude) */
	for (int i = 0; i < w && i <= half; i++) {
		int px = (0 * w + i) * 4; /* row 0, pixel i, RGBA */
		buf[px + 0] = engine->fft_magnitudes[i]; /* R = magnitude */
		buf[px + 1] = 0.0f; /* G */
		buf[px + 2] = 0.0f; /* B */
		buf[px + 3] = 1.0f; /* A */
	}

	/* Row 1: PCM waveform (512 samples from ring buffer) */
	for (int i = 0; i < w; i++) {
		int pcm_idx = (engine->pcm_write_pos + i * (VJLINK_FFT_SIZE / w))
			% VJLINK_FFT_SIZE;
		int px = (1 * w + i) * 4;
		buf[px + 0] = engine->pcm_ring[pcm_idx]; /* R = sample */
		buf[px + 1] = 0.0f;
		buf[px + 2] = 0.0f;
		buf[px + 3] = 1.0f;
	}

	/* Row 2: Aggregate data */
	/* Pixels 0-3: Bass, LowMid, HighMid, Treble (smoothed in R, peak in G) */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		int px = (2 * w + i) * 4;
		buf[px + 0] = engine->bands_smoothed[i]; /* R = smoothed */
		buf[px + 1] = engine->bands_peak[i];     /* G = peak */
		buf[px + 2] = 0.0f;
		buf[px + 3] = 1.0f;
	}

	/* Pixels 4-7: Chronotensity per band (R = chronotensity normalized) */
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		int px = (2 * w + 4 + i) * 4;
		buf[px + 0] = engine->chronotensity[i] / CHRONO_MAX; /* R = normalized 0-1 */
		buf[px + 1] = engine->bands_raw[i];                   /* G = raw band value */
		buf[px + 2] = engine->onset_strength;                  /* B = onset strength */
		buf[px + 3] = 1.0f;
	}

	/* Pixel 8: beat_phase(R), bpm_normalized(G), beat_confidence(B), rms(A) */
	{
		int px = (2 * w + 8) * 4;
		buf[px + 0] = ctx->beat_phase;
		buf[px + 1] = ctx->bpm / 300.0f; /* normalize BPM to 0-1 (max 300) */
		buf[px + 2] = ctx->beat_confidence;
		buf[px + 3] = engine->rms;
	}

	/* Row 3: Band history (scrolling) */
	uint32_t hist_pos = engine->history_write_pos;
	for (int i = 0; i < w; i++) {
		int hist_idx = (hist_pos + i) % w;
		int px = (3 * w + i) * 4;
		buf[px + 0] = engine->band_history[hist_idx][0]; /* R = bass */
		buf[px + 1] = engine->band_history[hist_idx][1]; /* G = lowmid */
		buf[px + 2] = engine->band_history[hist_idx][2]; /* B = highmid */
		buf[px + 3] = engine->band_history[hist_idx][3]; /* A = treble */
	}

	/* Display spectrum for the Web UI: 64 log-spaced bins (~23 Hz..12 kHz)
	 * from the real FFT, peak per bin, same dB mapping as the bands. */
	{
		float gain = ctx->audio_master_gain;
		if (gain < 0.01f) gain = 0.01f;
		for (int b = 0; b < VJLINK_SPECTRUM_BINS; b++) {
			int lo = (int)(powf(512.0f, (float)b / VJLINK_SPECTRUM_BINS));
			int hi = (int)(powf(512.0f, (float)(b + 1) / VJLINK_SPECTRUM_BINS));
			if (lo < 1) lo = 1;
			if (hi <= lo) hi = lo + 1;
			if (hi > half) hi = half;
			float peak = 0.0f;
			for (int k = lo; k < hi; k++)
				if (engine->fft_magnitudes[k] > peak)
					peak = engine->fft_magnitudes[k];
			/* Treble needs a tilt like the band gains (pink noise) */
			float tilt = 1.0f + 4.0f * (float)b / VJLINK_SPECTRUM_BINS;
			ctx->spectrum[b] = db_to_normalized(peak * tilt * gain);
		}
	}

	/* Update global context bands */
	float raw_mix = ctx->audio_raw_mix;
	if (raw_mix < 0.0f) raw_mix = 0.0f;
	if (raw_mix > 1.0f) raw_mix = 1.0f;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		float norm = engine->norm_smoothed[i] * (1.0f - raw_mix) +
		             engine->norm_raw[i] * raw_mix;
		ctx->bands_norm[i] = norm;
		/* Auto-level (default): bands follow the levelled values, so
		 * every effect reacts independent of the input volume */
		ctx->bands[i] = ctx->audio_auto_level ? norm :
			engine->bands_smoothed[i] * (1.0f - raw_mix) +
			engine->bands_raw[i] * raw_mix;
		ctx->bands_peak[i] = engine->bands_peak[i];
		ctx->bands_raw[i] = engine->bands_raw[i];
		ctx->chronotensity[i] = engine->chronotensity[i] / CHRONO_MAX;
	}
	ctx->onset_strength = engine->onset_strength;
	ctx->rms = engine->rms;

	/* Row 2, pixels 9-11: features for shaders that read the texture
	 *   9: beat_pulse, energy, brightness, drop
	 *  10: auto-levelled bands (bass, lowmid, highmid, treble)
	 *  11: energy_trend (0.5 = steady), kick, snare, hat */
	{
		int px = (2 * w + 9) * 4;
		buf[px + 0] = ctx->beat_pulse;
		buf[px + 1] = ctx->energy;
		buf[px + 2] = ctx->brightness;
		buf[px + 3] = ctx->drop;
		px = (2 * w + 10) * 4;
		for (int i = 0; i < VJLINK_NUM_BANDS; i++)
			buf[px + i] = ctx->bands_norm[i];
		px = (2 * w + 11) * 4;
		buf[px + 0] = ctx->energy_trend * 0.5f + 0.5f;
		buf[px + 1] = ctx->kick_onset;
		buf[px + 2] = ctx->snare_onset;
		buf[px + 3] = ctx->hat_onset;
	}
}

/* One analysis hop: FFT, band extraction, BPM tracking and texture
 * update. Called every VJLINK_FFT_HOP samples. */
static void process_hop(struct vjlink_audio_engine *engine)
{
	/* Only one engine drives the shared audio state. Another engine
	 * takes over when the current owner has been silent for 0.5 s
	 * (filter disabled/removed, source stopped). */
	{
		struct vjlink_context *octx = vjlink_get_context();
		uint64_t now = os_gettime_ns();
		if (octx->audio_owner != engine) {
			if (octx->audio_owner && now - octx->audio_last_ns < 500000000ULL)
				return;
			octx->audio_owner = engine;
			blog(LOG_INFO, "[VJLink] Audio engine %p now drives the analysis",
			     (void *)engine);
		}
		octx->audio_last_ns = now;
	}

	/* Measure the real analysis rate for the diagnostics panel */
	{
		uint64_t now = os_gettime_ns();
		if (!engine->hop_window_start_ns)
			engine->hop_window_start_ns = now;
		engine->hop_window_count++;
		uint64_t dt = now - engine->hop_window_start_ns;
		if (dt >= 1000000000ULL) {
			vjlink_get_context()->audio_hop_hz =
				(float)((double)engine->hop_window_count * 1e9 / (double)dt);
			engine->hop_window_count = 0;
			engine->hop_window_start_ns = now;
		}
	}

	run_fft(engine);
	extract_bands(engine);

	/* Feed spectral flux to BPM detector */
	struct vjlink_context *ctx = vjlink_get_context();
	if (engine->bpm && engine->bpm_enabled) {
		vjlink_bpm_detector_process(engine->bpm,
			engine->fft_magnitudes,
			VJLINK_FFT_SIZE / 2 + 1);

		float old_phase = ctx->beat_phase;
		ctx->bpm = vjlink_bpm_detector_get_bpm(engine->bpm);
		ctx->beat_confidence = vjlink_bpm_detector_get_confidence(engine->bpm);
		float new_phase = apply_beat_gate(engine, ctx, old_phase,
			vjlink_bpm_detector_get_beat_phase(engine->bpm));
		ctx->beat_phase = new_phase;

		/* Store onset strength for effects */
		engine->onset_strength = vjlink_bpm_detector_get_onset_strength(engine->bpm);

		/* BPM-derived subdivisions. beat_phase wraps 0->1 each beat;
		 * we count beats and derive 1/8, 1/16, 2-beat, 4-beat phases.
		 * Only a real wrap (large backwards jump) counts as a beat -
		 * small backwards PLL corrections or a tap reset must not
		 * advance the bar counter. */
		if (old_phase - new_phase > 0.5f) {
			ctx->beat_count++;
		}
		ctx->beat_1_4 = new_phase;
		float p2 = new_phase * 2.0f;
		ctx->beat_1_8 = p2 - (float)((int)p2);
		float p4 = new_phase * 4.0f;
		ctx->beat_1_16 = p4 - (float)((int)p4);
		ctx->beat_2_1 = ((float)(ctx->beat_count & 1) + new_phase) * 0.5f;
		ctx->beat_4_1 = ((float)(ctx->beat_count & 3) + new_phase) * 0.25f;

		/* Clean per-beat hit for effects: 1 on the beat, ~0 by the
		 * next one; only with a believable tempo */
		if (ctx->bpm > 0.0f && ctx->beat_confidence >= 0.1f &&
		    !engine->beat_held)
			ctx->beat_pulse = expf(-new_phase * 5.0f);
		else
			ctx->beat_pulse *= 0.9f;
	} else if (!engine->bpm_enabled) {
		ctx->beat_active = 0.0f;
		ctx->beat_pulse *= 0.9f;
		/* BPM disabled: decay beat outputs so beat-synced
		 * effects stop pulsing instead of freezing mid-phase. */
		ctx->bpm = 0.0f;
		ctx->beat_confidence = 0.0f;
		ctx->beat_phase *= 0.9f;
		ctx->beat_1_4 = ctx->beat_phase;
		ctx->beat_1_8 *= 0.9f;
		ctx->beat_1_16 *= 0.9f;
		ctx->beat_2_1 *= 0.9f;
		ctx->beat_4_1 *= 0.9f;
		engine->onset_strength *= 0.9f;
		ctx->onset_strength = engine->onset_strength;
	}

	/* Update band history */
	uint32_t hp = engine->history_write_pos;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++)
		engine->band_history[hp][i] = engine->bands_smoothed[i];
	engine->history_write_pos = (hp + 1) % VJLINK_AUDIO_TEX_WIDTH;

	/* Write audio texture CPU buffer */
	write_audio_texture(engine);

	/* Swap double buffer */
	vjlink_audio_buffer_swap();
}

void vjlink_audio_engine_process(struct vjlink_audio_engine *engine,
                                 const float *data,
                                 uint32_t frames,
                                 uint32_t channels)
{
	if (!engine || !data || frames == 0 || channels == 0)
		return;

	update_band_bins(engine, false);
	{
		struct vjlink_context *ctx = vjlink_get_context();
		if (ctx->audio_owner == engine || ctx->audio_owner == NULL)
			ctx->audio_sample_rate = engine->sample_rate
				? (float)engine->sample_rate : 48000.0f;
	}

	/* Manual tempo (TapBPM / SetBPM) arrives through a mailbox and is
	 * applied here on the audio thread, by the engine that drives the
	 * analysis (or any engine while none does yet). */
	{
		struct vjlink_context *ctx = vjlink_get_context();
		float manual_bpm = 0.0f;
		if (engine->bpm &&
		    (ctx->audio_owner == engine || ctx->audio_owner == NULL) &&
		    vjlink_manual_bpm_consume(&ctx->manual_bpm_mailbox, &manual_bpm)) {
			vjlink_bpm_detector_manual_tap(engine->bpm, manual_bpm);
			ctx->bpm = manual_bpm;
			ctx->beat_confidence = 1.0f;
			ctx->beat_phase = 0.0f;
		}
	}

	/* Compute RMS over incoming frames */
	{
		float sum_sq = 0.0f;
		for (uint32_t f = 0; f < frames; f++) {
			float sample = 0.0f;
			for (uint32_t c = 0; c < channels; c++)
				sample += data[f * channels + c];
			sample /= (float)channels;
			sum_sq += sample * sample;
		}
		float raw_rms = sqrtf(sum_sq / frames);
		float norm_rms = db_to_normalized(raw_rms);
		engine->rms += 0.5f * (norm_rms - engine->rms);
	}

	/* Mix down to mono, write to ring buffer and run one analysis hop
	 * every VJLINK_FFT_HOP samples. OBS delivers 1024-frame packets, so
	 * the hop must be processed inside the loop - running it once per
	 * packet would halve the analysis rate and break the hop timing the
	 * BPM detector relies on. */
	for (uint32_t f = 0; f < frames; f++) {
		float sample = 0.0f;
		for (uint32_t c = 0; c < channels; c++) {
			sample += data[f * channels + c];
		}
		sample /= (float)channels;

		engine->pcm_ring[engine->pcm_write_pos] = sample;
		engine->pcm_write_pos = (engine->pcm_write_pos + 1) % VJLINK_FFT_SIZE;
		engine->pcm_samples_since_fft++;

		if (engine->pcm_samples_since_fft >= VJLINK_FFT_HOP) {
			engine->pcm_samples_since_fft = 0;
			process_hop(engine);
		}
	}
}

void vjlink_audio_engine_get_bands(struct vjlink_audio_engine *engine,
                                   float *bands_out)
{
	if (!engine || !bands_out)
		return;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++)
		bands_out[i] = engine->bands_smoothed[i];
}

float vjlink_audio_engine_get_rms(struct vjlink_audio_engine *engine)
{
	return engine ? engine->rms : 0.0f;
}

void vjlink_audio_engine_set_band_gains(struct vjlink_audio_engine *engine,
                                        const float gains[VJLINK_NUM_BANDS])
{
	if (!engine || !gains)
		return;
	for (int i = 0; i < VJLINK_NUM_BANDS; i++) {
		float g = gains[i];
		if (g < 0.0f) g = 0.0f;
		if (g > 4.0f) g = 4.0f;
		engine->user_band_gains[i] = g;
	}
}

void vjlink_audio_engine_set_bpm_enabled(struct vjlink_audio_engine *engine,
                                         bool enabled)
{
	if (!engine)
		return;
	engine->bpm_enabled = enabled;
}

struct vjlink_bpm_detector *vjlink_audio_engine_get_bpm_detector(
        struct vjlink_audio_engine *engine)
{
	return engine ? engine->bpm : NULL;
}
