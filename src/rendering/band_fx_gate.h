#pragma once

/*
 * Band FX performance controls: master switch, per-band mute, solo and a
 * short manual "test fire". Pure helpers (unit tested in core regressions).
 */

#include <stdbool.h>
#include <stdint.h>

#define VJLINK_BAND_FX_NO_SOLO (-1)

/* Below this activation a band effect is neither drawn nor shown as
 * firing in the Web UI (the release tail used to keep effects that
 * ignore band_activation fully on for seconds) */
#define VJLINK_BAND_FX_VISIBLE 0.02f

/* May this band fire from the music right now? */
static inline bool vjlink_band_fx_allowed(bool master_on, uint32_t mute_mask,
                                          int solo_band, int band)
{
	if (!master_on || band < 0 || band > 31)
		return false;
	if (mute_mask & (1u << band))
		return false;
	return solo_band < 0 || solo_band == band;
}

/* Activation a band slot aims for this frame. A running test fire wins
 * over everything (it is an explicit button press); otherwise the music
 * drives it only when the band is allowed to fire. */
static inline float vjlink_band_fx_target(float music_activation, bool allowed,
                                          bool testing, float intensity)
{
	if (testing) {
		float v = intensity > 0.0f ? intensity : 1.0f;
		return v > 1.0f ? 1.0f : v;
	}
	return allowed ? music_activation : 0.0f;
}

/* Opacity a band effect is composited with: a full hit shows it fully,
 * the release tail fades it out, so every effect - also the ones whose
 * shader ignores band_activation - follows its trigger. Continuous
 * visuals (screen ring, 3D logo) stay fully opaque. */
static inline float vjlink_band_fx_opacity(float activation, bool continuous)
{
	if (continuous)
		return 1.0f;
	if (!(activation >= VJLINK_BAND_FX_VISIBLE))
		return 0.0f;
	float o = activation * 2.0f;
	return o > 1.0f ? 1.0f : o;
}
