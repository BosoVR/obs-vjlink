#include "audio/band_edges.h"

#include <math.h>

const float VJLINK_BAND_EDGES_DEFAULT[VJLINK_BAND_EDGE_COUNT] = {
	20.0f, 234.0f, 984.0f, 3984.0f, 12000.0f
};

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

void vjlink_band_edges_sanitize(const float in[VJLINK_BAND_EDGE_COUNT],
                                float out[VJLINK_BAND_EDGE_COUNT])
{
	float e[VJLINK_BAND_EDGE_COUNT];
	for (int k = 0; k < VJLINK_BAND_EDGE_COUNT; k++) {
		if (!in || !isfinite(in[k])) {
			for (int d = 0; d < VJLINK_BAND_EDGE_COUNT; d++)
				out[d] = VJLINK_BAND_EDGES_DEFAULT[d];
			return;
		}
		e[k] = clampf(in[k], VJLINK_BAND_EDGE_MIN_HZ,
		              VJLINK_BAND_EDGE_MAX_HZ);
	}

	/* Push upwards so every edge sits above its lower neighbour... */
	for (int k = 1; k < VJLINK_BAND_EDGE_COUNT; k++) {
		float min_here = e[k - 1] * VJLINK_BAND_EDGE_MIN_RATIO;
		if (e[k] < min_here)
			e[k] = min_here;
	}
	/* ...then pull back down from the top if that ran past the limit */
	if (e[VJLINK_BAND_EDGE_COUNT - 1] > VJLINK_BAND_EDGE_MAX_HZ)
		e[VJLINK_BAND_EDGE_COUNT - 1] = VJLINK_BAND_EDGE_MAX_HZ;
	for (int k = VJLINK_BAND_EDGE_COUNT - 2; k >= 0; k--) {
		float max_here = e[k + 1] / VJLINK_BAND_EDGE_MIN_RATIO;
		if (e[k] > max_here)
			e[k] = max_here;
	}

	for (int k = 0; k < VJLINK_BAND_EDGE_COUNT; k++)
		out[k] = e[k];
}

float vjlink_spectrum_bar_magnitude(const float *magnitudes, int half,
                                    int bar, int bars)
{
	if (!magnitudes || half < 2 || bars < 1 || bar < 0 || bar >= bars)
		return 0.0f;
	float lo = powf(512.0f, (float)bar / bars);
	float hi = powf(512.0f, (float)(bar + 1) / bars);
	if (hi > (float)(half - 1))
		hi = (float)(half - 1);
	if (lo > hi)
		lo = hi;

	if (hi - lo < 1.0f) {
		/* Narrower than one FFT bin: sample at the bar's center */
		float c = sqrtf(lo * hi);
		int k0 = (int)c;
		if (k0 < 1)
			k0 = 1;
		if (k0 > half - 2)
			k0 = half - 2;
		float t = c - (float)k0;
		if (t < 0.0f)
			t = 0.0f;
		if (t > 1.0f)
			t = 1.0f;
		return magnitudes[k0] * (1.0f - t) + magnitudes[k0 + 1] * t;
	}

	int k_lo = (int)ceilf(lo);
	int k_hi = (int)floorf(hi);
	if (k_lo < 1)
		k_lo = 1;
	if (k_hi < k_lo)
		k_hi = k_lo;
	if (k_hi > half - 1)
		k_hi = half - 1;
	float peak = 0.0f;
	for (int k = k_lo; k <= k_hi; k++)
		if (magnitudes[k] > peak)
			peak = magnitudes[k];
	return peak;
}

void vjlink_band_edges_to_bins(const float edges[VJLINK_BAND_EDGE_COUNT],
                               float sample_rate, int fft_size,
                               int lo[VJLINK_BAND_EDGE_COUNT - 1],
                               int hi[VJLINK_BAND_EDGE_COUNT - 1])
{
	int half = fft_size / 2;
	float sr = sample_rate > 0.0f ? sample_rate : 48000.0f;
	int prev_hi = 0;
	for (int b = 0; b < VJLINK_BAND_EDGE_COUNT - 1; b++) {
		int l = (int)(edges[b] * fft_size / sr + 0.5f);
		int h = (int)(edges[b + 1] * fft_size / sr + 0.5f) - 1;
		if (l <= prev_hi)
			l = prev_hi + 1;
		if (l < 1)
			l = 1;
		if (l > half)
			l = half;
		if (h > half)
			h = half;
		if (h < l)
			h = l;
		lo[b] = l;
		hi[b] = h;
		prev_hi = h;
	}
}
