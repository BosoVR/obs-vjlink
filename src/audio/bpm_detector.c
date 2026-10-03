
#include "bpm_detector.h"
#include "vjlink_context.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <obs-module.h>

/* Onset detection parameters */
#define ONSET_HISTORY_SIZE  512  /* ~5.3 seconds at 10ms hop */
#define MEDIAN_WINDOW       7
#define ONSET_THRESHOLD_MUL 1.3f

/* Autocorrelation parameters */
#define AUTOCORR_SIZE       384  /* lags to test (~4 seconds) */
#define MIN_BPM             80.0f
#define MAX_BPM             230.0f  /* hardtechno/rawstyle range */

/* IOI histogram */
#define IOI_HIST_BINS       600  /* 5ms bins, covers 0-3000ms */
#define IOI_BIN_MS          5.0f
#define IOI_MAX_INTERVAL_MS 2000.0f

/* PLL parameters */
#define PLL_CORRECTION_RATE 0.05f

/* Silence detection */
#define SILENCE_THRESHOLD   0.005f  /* flux below this = silence */
#define SILENCE_RESET_HOPS  200     /* ~2 seconds of silence before reset */

/* Manual tap: suppress auto-correlation for ~8s after a tap so the
 * tapped tempo is not immediately overwritten by the detector. */
#define TAP_HOLD_HOPS       750

/* Half-tempo lock rescue: if the autocorrelation locks below the techno
 * floor (120 BPM) and the octave-up lag shows comparable correlation,
 * prefer the faster interpretation (95 -> 190 for hardtechno etc.). */
#define TEMPO_TECHNO_FLOOR  120.0f
#define TEMPO_PREFER_MAX    195.0f
#define TEMPO_UPGRADE_RATIO 0.72f

/* Tempo change (track change in a DJ mix): a new tempo outside the +-20%
 * smoothing window is accepted once it has been measured consistently
 * for this many autocorrelation runs (~2 s at one run per 25 hops). */
#define TEMPO_JUMP_CONFIRM_RUNS 8
#define TEMPO_JUMP_TOLERANCE    0.04f

struct vjlink_bpm_detector {
	/* Previous FFT magnitudes (for spectral flux) */
	float    *prev_magnitudes;
	uint32_t  num_bins;

	/* Onset strength history (circular buffer) */
	float     onset_history[ONSET_HISTORY_SIZE];
	uint32_t  onset_write_pos;
	uint32_t  onset_count;

	/* Inter-onset interval histogram */
	float     ioi_histogram[IOI_HIST_BINS];

	/* Onset timestamps (in hop units) for IOI calculation */
	uint32_t  onset_times[ONSET_HISTORY_SIZE];
	uint32_t  onset_time_count;
	uint32_t  onset_time_write_pos;

	/* Autocorrelation result */
	float     autocorr[AUTOCORR_SIZE];

	/* Current hop count (monotonically increasing) */
	uint64_t  hop_count;

	/* Detected BPM and confidence */
	float     bpm;
	float     confidence;

	/* Phase-locked loop state */
	float     beat_phase;       /* 0.0 - 1.0 */
	float     beat_period_hops; /* expected beat interval in hops */
	float     phase_increment;  /* per-hop phase step */

	/* Onset strength (for external use) */
	float     onset_strength;     /* 0-1, decays after onset */

	/* Silence detection */
	uint32_t  silence_counter;    /* hops since last onset */

	/* Timing */
	float     hop_duration_ms;  /* duration of one hop in milliseconds */
	uint32_t  sample_rate;

	/* Manual tap override */
	uint32_t  tap_hold_hops;    /* hops remaining where auto-corr is suppressed */

	/* Pending tempo jump candidate (see TEMPO_JUMP_CONFIRM_RUNS) */
	float     jump_candidate_bpm;
	uint32_t  jump_candidate_runs;
};

static int float_compare(const void *a, const void *b)
{
	float fa = *(const float *)a;
	float fb = *(const float *)b;
	if (fa < fb) return -1;
	if (fa > fb) return 1;
	return 0;
}

static float median_filter(const float *data, uint32_t pos, uint32_t size, int window)
{
	float sorted[MEDIAN_WINDOW];
	int half = window / 2;
	int count = 0;

	for (int i = -half; i <= half; i++) {
		int idx = (int)pos + i;
		if (idx < 0) idx += (int)size;
		else if ((uint32_t)idx >= size) idx -= (int)size;
		sorted[count++] = data[idx];
	}

	qsort(sorted, count, sizeof(float), float_compare);
	return sorted[count / 2];
}

struct vjlink_bpm_detector *vjlink_bpm_detector_create(uint32_t sample_rate)
{
	struct vjlink_bpm_detector *det = calloc(1, sizeof(*det));
	if (!det)
		return NULL;

	det->sample_rate = sample_rate;
	det->hop_duration_ms = (float)VJLINK_FFT_HOP / (float)sample_rate * 1000.0f;
	det->bpm = 0.0f;
	det->confidence = 0.0f;
	det->beat_phase = 0.0f;
	det->beat_period_hops = 0.0f;
	det->phase_increment = 0.0f;

	blog(LOG_INFO, "[VJLink] BPM detector created (hop: %.1fms)", det->hop_duration_ms);
	return det;
}

void vjlink_bpm_detector_destroy(struct vjlink_bpm_detector *det)
{
	if (!det)
		return;
	free(det->prev_magnitudes);
	free(det);
}

static float compute_spectral_flux(struct vjlink_bpm_detector *det,
                                   const float *magnitudes, uint32_t num_bins)
{
	float flux = 0.0f;

	if (det->prev_magnitudes && det->num_bins == num_bins) {
		for (uint32_t i = 0; i < num_bins; i++) {
			float diff = magnitudes[i] - det->prev_magnitudes[i];
			if (diff > 0.0f) {
				/* Weight bass frequencies higher for kick detection */
				float weight = (i < num_bins / 8) ? 3.0f :
				               (i < num_bins / 4) ? 1.5f : 1.0f;
				flux += diff * weight;
			}
		}
	}

	/* Store current magnitudes for next frame */
	if (!det->prev_magnitudes || det->num_bins != num_bins) {
		free(det->prev_magnitudes);
		det->prev_magnitudes = malloc(num_bins * sizeof(float));
		det->num_bins = num_bins;
	}
	memcpy(det->prev_magnitudes, magnitudes, num_bins * sizeof(float));

	return flux;
}

static bool detect_onset(struct vjlink_bpm_detector *det, float flux)
{
	/* Store in history */
	det->onset_history[det->onset_write_pos] = flux;

	/* Compute adaptive threshold via median filter */
	bool is_onset = false;
	if (det->onset_count >= MEDIAN_WINDOW) {
		float threshold = median_filter(det->onset_history,
			det->onset_write_pos, ONSET_HISTORY_SIZE,
			MEDIAN_WINDOW);
		threshold *= ONSET_THRESHOLD_MUL;

		if (flux > threshold && flux > 0.01f)
			is_onset = true;
	}

	det->onset_write_pos = (det->onset_write_pos + 1) % ONSET_HISTORY_SIZE;
	if (det->onset_count < ONSET_HISTORY_SIZE)
		det->onset_count++;

	return is_onset;
}

static void update_ioi_histogram(struct vjlink_bpm_detector *det)
{
	/* Decay existing histogram */
	for (int i = 0; i < IOI_HIST_BINS; i++)
		det->ioi_histogram[i] *= 0.99f;

	/* Compute intervals between recent onsets */
	uint32_t count = det->onset_time_count;
	if (count < 2)
		return;

	/* Check intervals from the newest onset to previous onsets */
	uint32_t newest_pos = (det->onset_time_write_pos + ONSET_HISTORY_SIZE - 1) % ONSET_HISTORY_SIZE;
	uint32_t newest_time = det->onset_times[newest_pos];

	for (uint32_t i = 1; i < count && i < 32; i++) {
		uint32_t prev_pos = (newest_pos + ONSET_HISTORY_SIZE - i) % ONSET_HISTORY_SIZE;
		uint32_t prev_time = det->onset_times[prev_pos];

		float interval_ms = (float)(newest_time - prev_time) * det->hop_duration_ms;
		if (interval_ms > IOI_MAX_INTERVAL_MS)
			break;

		int bin = (int)(interval_ms / IOI_BIN_MS);
		if (bin >= 0 && bin < IOI_HIST_BINS) {
			/* Weight recent intervals higher */
			float weight = 1.0f / (float)(i);
			det->ioi_histogram[bin] += weight;
		}
	}
}

static void run_autocorrelation(struct vjlink_bpm_detector *det)
{
	/* Manual tap override active: keep the tapped tempo stable */
	if (det->tap_hold_hops > 0)
		return;

	/* Autocorrelation of onset strength signal */
	uint32_t n = det->onset_count;
	if (n < AUTOCORR_SIZE)
		return;

	/* Linearize the ring buffer once (oldest -> newest) and smooth it
	 * with a [1 2 1]/4 kernel. The raw onset signal is a train of
	 * single-hop spikes: when the true beat period falls between two
	 * integer lags its peak splits in half, and a multi-beat lag that
	 * happens to be integer (e.g. 1.5 beats kick->offbeat hat) wins. */
	float raw[ONSET_HISTORY_SIZE];
	float sig[ONSET_HISTORY_SIZE];
	uint32_t start = (det->onset_write_pos + ONSET_HISTORY_SIZE - n) % ONSET_HISTORY_SIZE;
	for (uint32_t i = 0; i < n; i++)
		raw[i] = det->onset_history[(start + i) % ONSET_HISTORY_SIZE];

	float mean = 0.0f;
	for (uint32_t i = 0; i < n; i++) {
		float prev = raw[i > 0 ? i - 1 : 0];
		float next = raw[i + 1 < n ? i + 1 : n - 1];
		sig[i] = 0.25f * prev + 0.5f * raw[i] + 0.25f * next;
		mean += sig[i];
	}
	mean /= (float)n;
	for (uint32_t i = 0; i < n; i++)
		sig[i] -= mean;

	/* Compute autocorrelation for each lag */
	float max_corr = 0.0f;
	int best_lag = 0;

	/* Lag range corresponding to MIN_BPM..MAX_BPM, extended up to
	 * 2x max_lag so octave-disambiguation reads at half_lag
	 * (= double tempo) hit real computed values instead of zeros. */
	float min_lag = 60000.0f / MAX_BPM / det->hop_duration_ms;
	float max_lag = 60000.0f / MIN_BPM / det->hop_duration_ms;
	int min_lag_i = (int)(min_lag + 0.5f);
	int max_lag_i = (int)(max_lag * 2.0f + 0.5f);
	/* The peak search itself must stay inside MIN_BPM..MAX_BPM; the
	 * extended lags only serve the octave check below. Otherwise a
	 * multi-beat lag (40-80 BPM) can win and be reported as tempo. */
	int search_max_lag_i = (int)(max_lag + 0.5f);
	if (min_lag_i < 2)
		min_lag_i = 2;
	if (max_lag_i >= AUTOCORR_SIZE) max_lag_i = AUTOCORR_SIZE - 1;
	if (max_lag_i >= (int)n) max_lag_i = (int)n - 1;
	if (search_max_lag_i > max_lag_i) search_max_lag_i = max_lag_i;

	for (int lag = min_lag_i; lag <= max_lag_i; lag++) {
		float corr = 0.0f;
		float norm_a = 0.0f;
		float norm_b = 0.0f;

		for (uint32_t i = 0; i < n - lag; i++) {
			float a = sig[i];
			float b = sig[i + lag];
			corr += a * b;
			norm_a += a * a;
			norm_b += b * b;
		}

		if (norm_a > 0.0f && norm_b > 0.0f) {
			corr /= sqrtf(norm_a * norm_b);
		} else {
			corr = 0.0f;
		}

		det->autocorr[lag] = corr;
		if (lag <= search_max_lag_i && corr > max_corr) {
			max_corr = corr;
			best_lag = lag;
		}
	}

	/* Offbeat-heavy material (kick + open hat on every 8th) produces
	 * near-identical peaks at 1, 1.5 and 2 beats; whichever is highest
	 * by a hair used to win (132 BPM read as 88). Take the shortest lag
	 * among the peaks within 10% of the maximum - the fundamental - and
	 * leave octave preference to the disambiguation below. */
	if (best_lag > 0) {
		for (int lag = min_lag_i + 1; lag < best_lag; lag++) {
			float c = det->autocorr[lag];
			if (c >= max_corr * 0.9f &&
			    c >= det->autocorr[lag - 1] && c >= det->autocorr[lag + 1]) {
				best_lag = lag;
				max_corr = c;
				break;
			}
		}
	}

	if (best_lag > 0 && max_corr > 0.1f) {
		/* Parabolic interpolation around the peak: integer lags are
		 * ~10.7 ms apart, which alone gives +-2 BPM steps at 170 BPM. */
		float lag_f = (float)best_lag;
		if (best_lag > min_lag_i && best_lag < max_lag_i) {
			float y0 = det->autocorr[best_lag - 1];
			float y1 = det->autocorr[best_lag];
			float y2 = det->autocorr[best_lag + 1];
			float denom = y0 - 2.0f * y1 + y2;
			if (denom < -1e-6f) {
				float delta = 0.5f * (y0 - y2) / denom;
				if (delta > -0.5f && delta < 0.5f)
					lag_f += delta;
			}
		}
		float bpm_from_autocorr = 60000.0f / (lag_f * det->hop_duration_ms);

		/* Tempo octave disambiguation.
		 * Club music (120-230 BPM) often locks onto its HALF tempo
		 * because the every-other-beat autocorrelation peak can be
		 * stronger than the per-beat peak. Resolve using real
		 * correlation values at the octave lags plus a preference
		 * window covering hardtechno/rawstyle (120-195 BPM). */
		{
			int half_lag = best_lag * 2;   /* lag of half tempo */
			int double_lag = best_lag / 2; /* lag of double tempo */
			float half_corr = 0.0f, double_corr = 0.0f;

			if (half_lag >= min_lag_i && half_lag <= max_lag_i)
				half_corr = det->autocorr[half_lag];
			if (double_lag >= min_lag_i)
				double_corr = det->autocorr[double_lag];

			float half_bpm = bpm_from_autocorr / 2.0f;
			float double_bpm = bpm_from_autocorr * 2.0f;

			const float prefer_min = TEMPO_TECHNO_FLOOR;
			const float prefer_max = TEMPO_PREFER_MAX;
			bool curr_in_range = bpm_from_autocorr >= prefer_min &&
			                     bpm_from_autocorr <= prefer_max;
			bool half_in_range = half_bpm >= prefer_min &&
			                     half_bpm <= prefer_max;
			bool double_in_range = double_bpm >= prefer_min &&
			                       double_bpm <= prefer_max;

			/* If detected BPM is outside the window but an octave
			 * variant is inside and has decent correlation, prefer it */
			if (!curr_in_range && half_in_range &&
			    half_corr > max_corr * 0.6f) {
				bpm_from_autocorr = half_bpm;
				max_corr = half_corr;
			} else if (!curr_in_range && double_in_range &&
			           double_corr > max_corr * 0.6f) {
				bpm_from_autocorr = double_bpm;
				max_corr = double_corr;
			}

			/* Half-tempo lock rescue: locked below the techno floor
			 * while the faster period carries comparable correlation
			 * -> evidence-based upgrade to the doubled tempo.
			 * Also covers uptempo material (200-230 BPM) that the
			 * preference window deliberately does not contain. */
			if (bpm_from_autocorr >= MIN_BPM &&
			    bpm_from_autocorr < TEMPO_TECHNO_FLOOR &&
			    double_bpm <= MAX_BPM &&
			    double_corr > max_corr * TEMPO_UPGRADE_RATIO) {
				bpm_from_autocorr = double_bpm;
				max_corr = (max_corr + double_corr) * 0.5f;
			}
		}

		/* Also check IOI histogram for dominant interval */
		int best_hist_bin = 0;
		float best_hist_val = 0.0f;
		int min_bin = (int)(60000.0f / MAX_BPM / IOI_BIN_MS);
		int max_bin = (int)(60000.0f / MIN_BPM / IOI_BIN_MS);
		if (max_bin >= IOI_HIST_BINS) max_bin = IOI_HIST_BINS - 1;

		for (int i = min_bin; i <= max_bin; i++) {
			if (det->ioi_histogram[i] > best_hist_val) {
				best_hist_val = det->ioi_histogram[i];
				best_hist_bin = i;
			}
		}

		float bpm_from_hist = 0.0f;
		if (best_hist_bin > 0 && best_hist_val > 0.5f) {
			bpm_from_hist = 60000.0f / (best_hist_bin * IOI_BIN_MS);
		}

		/* Weighted average (60% autocorr, 40% histogram) - but only when
		 * both agree. The histogram often peaks on a different octave
		 * (2-beat or offbeat interval); averaging two octaves yields a
		 * tempo that is neither (e.g. 132 -> 107 BPM). Fold the
		 * histogram estimate onto the autocorr octave first and ignore
		 * it if it still disagrees. */
		float new_bpm = bpm_from_autocorr;
		if (bpm_from_hist > 0.0f) {
			while (bpm_from_hist < bpm_from_autocorr * 0.75f)
				bpm_from_hist *= 2.0f;
			while (bpm_from_hist > bpm_from_autocorr * 1.5f)
				bpm_from_hist *= 0.5f;
			if (fabsf(bpm_from_hist - bpm_from_autocorr) <
			    bpm_from_autocorr * 0.06f)
				new_bpm = bpm_from_autocorr * 0.6f +
				          bpm_from_hist * 0.4f;
		}

		/* Smooth BPM changes */
		if (det->bpm > 0.0f) {
			/* Only update if within 20% of current, or if confidence is low */
			float ratio = new_bpm / det->bpm;
			if (ratio > 0.8f && ratio < 1.2f) {
				det->bpm += 0.1f * (new_bpm - det->bpm);
				det->jump_candidate_runs = 0;
			} else {
				/* Large jump: accept on clearly higher confidence,
				 * or once the new tempo has been stable for a few
				 * runs. Without the second path a tempo change of
				 * more than 20% (next track) never locked in.
				 * While the analysis window still mixes both tracks
				 * the new tempo often reads as its half; fold such
				 * candidates up like the half-tempo rescue does. */
				if (new_bpm < TEMPO_TECHNO_FLOOR &&
				    new_bpm * 2.0f <= MAX_BPM)
					new_bpm *= 2.0f;
				if (det->jump_candidate_runs > 0 &&
				    fabsf(new_bpm - det->jump_candidate_bpm) <
				    det->jump_candidate_bpm * TEMPO_JUMP_TOLERANCE) {
					det->jump_candidate_runs++;
				} else {
					det->jump_candidate_bpm = new_bpm;
					det->jump_candidate_runs = 1;
				}

				/* Even a high-confidence jump must repeat a few
				 * times: during a mix-over single runs produce
				 * transient octave/mixture values (e.g. 86 BPM
				 * on a 128 -> 174 transition). */
				if ((max_corr > det->confidence * 1.5f &&
				     det->jump_candidate_runs >= 3) ||
				    det->jump_candidate_runs >= TEMPO_JUMP_CONFIRM_RUNS) {
					det->bpm = new_bpm;
					det->jump_candidate_runs = 0;
				}
			}
		} else {
			det->bpm = new_bpm;
		}

		det->confidence = max_corr;

		/* Update PLL beat period */
		det->beat_period_hops = 60000.0f / det->bpm / det->hop_duration_ms;
		if (det->beat_period_hops > 0.0f) {
			det->phase_increment = 1.0f / det->beat_period_hops;
		}
	}
}

static void update_pll(struct vjlink_bpm_detector *det, bool is_onset)
{
	if (det->beat_period_hops <= 0.0f)
		return;

	/* Advance phase */
	det->beat_phase += det->phase_increment;

	/* Phase correction on onset, weighted by onset strength so strong
	 * kicks/snares dominate while weak offbeat ticks (hats, 16th stabs)
	 * barely drag the grid. Prevents beat-phase jitter on offbeat-heavy
	 * hardtechno material. */
	if (is_onset && det->confidence > 0.2f) {
		float strength = det->onset_strength;
		if (strength > 1.0f)
			strength = 1.0f;
		float rate = PLL_CORRECTION_RATE * (0.3f + 0.7f * strength);

		/* Calculate phase error: onset should occur near phase 0 or 1 */
		float phase_error = det->beat_phase;
		if (phase_error > 0.5f)
			phase_error -= 1.0f; /* wrap to [-0.5, 0.5] */

		/* Correct phase */
		det->beat_phase -= rate * phase_error;

		/* Slight tempo correction */
		det->phase_increment *= (1.0f - rate * 0.1f * phase_error);
	}

	/* Wrap phase to [0, 1) */
	while (det->beat_phase >= 1.0f)
		det->beat_phase -= 1.0f;
	while (det->beat_phase < 0.0f)
		det->beat_phase += 1.0f;
}

void vjlink_bpm_detector_process(struct vjlink_bpm_detector *det,
                                 const float *magnitudes,
                                 uint32_t num_bins)
{
	if (!det || !magnitudes)
		return;

	det->hop_count++;

	/* Decay manual tap hold */
	if (det->tap_hold_hops > 0)
		det->tap_hold_hops--;

	/* Decay onset strength */
	det->onset_strength *= 0.85f;

	/* Step 1: Spectral flux */
	float flux = compute_spectral_flux(det, magnitudes, num_bins);

	/* Step 2: Onset detection */
	bool is_onset = detect_onset(det, flux);

	/* Update onset strength on detection */
	if (is_onset) {
		det->onset_strength = fminf(1.0f, flux * 5.0f);
		det->silence_counter = 0;
	} else {
		det->silence_counter++;
	}

	/* Silence detection: reset BPM when no onsets for a while */
	if (det->silence_counter > SILENCE_RESET_HOPS) {
		det->bpm *= 0.98f;  /* fade out BPM */
		det->confidence *= 0.95f;
		det->phase_increment *= 0.98f;
		if (det->bpm < 1.0f) {
			det->bpm = 0.0f;
			det->confidence = 0.0f;
			det->beat_phase = 0.0f;
			det->phase_increment = 0.0f;
			det->beat_period_hops = 0.0f;
		}
	}

	/* Record onset timestamp */
	if (is_onset) {
		det->onset_times[det->onset_time_write_pos] = (uint32_t)(det->hop_count & 0xFFFFFFFF);
		det->onset_time_write_pos = (det->onset_time_write_pos + 1) % ONSET_HISTORY_SIZE;
		if (det->onset_time_count < ONSET_HISTORY_SIZE)
			det->onset_time_count++;
	}

	/* Step 3: Update IOI histogram on onset */
	if (is_onset)
		update_ioi_histogram(det);

	/* Step 4: Run autocorrelation periodically (every 25 hops = ~250ms) */
	if (det->hop_count % 25 == 0 && det->onset_count > 50)
		run_autocorrelation(det);

	/* Step 5: Update PLL */
	update_pll(det, is_onset);
}

float vjlink_bpm_detector_get_bpm(struct vjlink_bpm_detector *det)
{
	return det ? det->bpm : 0.0f;
}

float vjlink_bpm_detector_get_beat_phase(struct vjlink_bpm_detector *det)
{
	return det ? det->beat_phase : 0.0f;
}

float vjlink_bpm_detector_get_confidence(struct vjlink_bpm_detector *det)
{
	return det ? det->confidence : 0.0f;
}

float vjlink_bpm_detector_get_onset_strength(struct vjlink_bpm_detector *det)
{
	return det ? det->onset_strength : 0.0f;
}

void vjlink_bpm_detector_manual_tap(struct vjlink_bpm_detector *det, float bpm)
{
	if (!det || bpm <= 0.0f)
		return;

	if (bpm < 30.0f)
		bpm = 30.0f;
	if (bpm > 300.0f)
		bpm = 300.0f;

	det->bpm = bpm;
	if (det->confidence < 0.35f)
		det->confidence = 0.35f; /* enough for the PLL to correct */
	det->beat_period_hops = 60000.0f / bpm / det->hop_duration_ms;
	if (det->beat_period_hops > 0.0f)
		det->phase_increment = 1.0f / det->beat_period_hops;
	/* Tap = beat starts NOW */
	det->beat_phase = 0.0f;
	det->tap_hold_hops = TAP_HOLD_HOPS;
	det->silence_counter = 0;

	blog(LOG_INFO, "[VJLink] Manual BPM tap locked: %.1f BPM", bpm);
}
