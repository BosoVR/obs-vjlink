#pragma once

/*
 * AudioLink band edges (crossovers).
 *
 * Five frequencies in Hz split the spectrum into the four bands:
 *   edges[0] low cut   | Bass | edges[1] | Low-Mid | edges[2] |
 *   High-Mid | edges[3] | Treble | edges[4] high cut
 *
 * Pure functions, no OBS dependencies (unit tested in core regressions).
 */

#define VJLINK_BAND_EDGE_COUNT 5
#define VJLINK_BAND_EDGE_MIN_HZ 15.0f
#define VJLINK_BAND_EDGE_MAX_HZ 20000.0f
/* Neighbouring edges stay at least this ratio apart (~1/5 octave) so no
 * band can collapse to nothing */
#define VJLINK_BAND_EDGE_MIN_RATIO 1.15f

extern const float VJLINK_BAND_EDGES_DEFAULT[VJLINK_BAND_EDGE_COUNT];

/* Clamp to the audible range and force ascending edges with the minimum
 * spacing. Non-finite input falls back to the defaults. in and out may
 * be the same array. */
void vjlink_band_edges_sanitize(const float in[VJLINK_BAND_EDGE_COUNT],
                                float out[VJLINK_BAND_EDGE_COUNT]);

/* Map edges to inclusive FFT bin ranges for one sample rate. Ranges never
 * overlap and every band gets at least one bin. */
void vjlink_band_edges_to_bins(const float edges[VJLINK_BAND_EDGE_COUNT],
                               float sample_rate, int fft_size,
                               int lo[VJLINK_BAND_EDGE_COUNT - 1],
                               int hi[VJLINK_BAND_EDGE_COUNT - 1]);
