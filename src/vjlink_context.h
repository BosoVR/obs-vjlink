#pragma once

#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/threading.h>
#include <stdint.h>
#include <stdbool.h>
#include "audio/manual_bpm_mailbox.h"
#include "controls/pending_param_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations for subsystem pointers */
struct vjlink_band_effects;
struct vjlink_source_triggers;
struct vjlink_media_layers;

/* Audio texture dimensions */
#define VJLINK_AUDIO_TEX_WIDTH  512
#define VJLINK_AUDIO_TEX_HEIGHT 4
#define VJLINK_AUDIO_TEX_PIXELS (VJLINK_AUDIO_TEX_WIDTH * VJLINK_AUDIO_TEX_HEIGHT)

/* FFT configuration */
#define VJLINK_FFT_SIZE     2048
#define VJLINK_FFT_HOP      512
#define VJLINK_SAMPLE_RATE  48000

/* Frequency band count */
#define VJLINK_NUM_BANDS    4

/* Band indices */
#define VJLINK_BAND_BASS     0
#define VJLINK_BAND_LOWMID   1
#define VJLINK_BAND_HIGHMID  2
#define VJLINK_BAND_TREBLE   3

/* Maximum effect chain length */
#define VJLINK_MAX_EFFECTS  16

/* Maximum layers in compositor chain */
#define VJLINK_MAX_CHAIN    8

/* LFO count */
#define VJLINK_NUM_LFOS     4

/*
 * VJLinkContext - Global singleton shared by all modules.
 *
 * The audio thread writes to audio_cpu_buffer[write_idx].
 * The graphics thread reads from audio_cpu_buffer[1 - write_idx]
 * and uploads to audio_texture each frame.
 */
struct vjlink_context {
    /* GPU audio data texture (512x4 RGBA32F) */
    gs_texture_t    *audio_texture;
    bool             audio_texture_created;
    uint64_t         audio_upload_frame_ts; /* last upload (once per frame) */

    /* Final compositor frame (incl. band effects / luma alpha, without
     * debug overlay) for video wall sources. Graphics thread only. */
    gs_texture_t    *compositor_output;
    /* The compositor source (weak) and the OBS frame it last rendered:
     * video walls render it themselves when it isn't visible anywhere. */
    obs_weak_source_t *compositor_weak;
    volatile uint64_t compositor_frame_ts;
    uint32_t         compositor_width;
    uint32_t         compositor_height;

    /* CPU-side audio double buffer (RGBA float per pixel) */
    float            audio_cpu_buffer[2][VJLINK_AUDIO_TEX_PIXELS * 4];
    volatile long    audio_write_idx; /* 0 or 1, swapped atomically */

    /* Extracted audio features (written by audio thread, read by render) */
    volatile float   bands[VJLINK_NUM_BANDS];
    volatile float   bands_peak[VJLINK_NUM_BANDS];
    volatile float   bands_raw[VJLINK_NUM_BANDS];       /* unsmoothed raw */
    volatile float   chronotensity[VJLINK_NUM_BANDS];    /* cumulative energy (AudioLink-style) */
    volatile float   onset_strength;                      /* current onset detection value 0-1 */
    volatile float   beat_phase;
    volatile float   bpm;
    volatile float   beat_confidence;
    volatile float   rms;

    /* Per-band onset detection (kick=bass, snare=lowmid+highmid, hat=treble) */
    volatile float   kick_onset;     /* 0-1 spike on bass transient */
    volatile float   snare_onset;    /* 0-1 spike on mid transient */
    volatile float   hat_onset;      /* 0-1 spike on treble transient */

    /* Beat gate: 1 while kicks keep coming, 0 once the music (or the
     * kick) stops. While closed the beat finishes its current cycle and
     * holds, so beat-synced effects go quiet instead of pulsing on. */
    volatile float   beat_active;

    /* BPM-derived phase subdivisions (0..1, wraps every N beats) */
    volatile float   beat_1_4;       /* phase across 1 beat   (= beat_phase) */
    volatile float   beat_1_8;       /* phase across 1/2 beat (twice per beat) */
    volatile float   beat_1_16;      /* phase across 1/4 beat */
    volatile float   beat_2_1;       /* phase across 2 beats  (half-time) */
    volatile float   beat_4_1;       /* phase across 4 beats  (one bar)   */
    volatile uint32_t beat_count;    /* monotonic beat counter */

    /* Higher-level features for effects (audio thread):
     *  bands_norm   auto-levelled bands: 0..1 relative to the recent
     *               dynamic range of each band (volume independent)
     *  beat_pulse   1 on the beat, decays over the beat (0 without BPM)
     *  energy       overall loudness of the last seconds, auto-levelled
     *  brightness   spectral centroid, 0 = dark/bassy .. 1 = bright
     *  energy_trend -1 breakdown .. 0 steady .. +1 build-up
     *  drop         1 when the music drops after a breakdown/build-up,
     *               decays over ~2 s */
    volatile float   bands_norm[VJLINK_NUM_BANDS];
    volatile float   beat_pulse;
    volatile float   energy;
    volatile float   brightness;
    volatile float   energy_trend;
    volatile float   drop;
    bool             audio_auto_level; /* bands follow bands_norm */

    /* Display spectrum: 64 log-spaced bins, 0..1 (audio thread) */
#define VJLINK_SPECTRUM_BINS 64
    volatile float   spectrum[VJLINK_SPECTRUM_BINS];

    /* Audio ownership: with several VJLink Audio Analyzer filters only
     * one engine drives the shared audio values (no flip-flopping).
     * Audio thread only. */
    void            *audio_owner;
    volatile uint64_t audio_last_ns; /* last analysis hop of the owner */

    /* Diagnostics */
    volatile float   audio_hop_hz;   /* analysis hops per second */
    volatile float   render_fps;     /* compositor frames rendered per second */
    volatile bool    state_transparent_bg; /* mirrored from compositor */
    volatile bool    state_debug_overlay;

    /* Saved band slots restored at startup (state file), applied on the
     * render thread once the compositor exists. Guarded by `mutex`. */
#define VJLINK_RESTORE_BAND_PARAMS 32
    struct {
        char  effect_id[64];
        float threshold, intensity, attack, release, hold, blend_alpha;
        int   blend_mode;
        int   param_count;
        struct { char name[64]; float value; } params[VJLINK_RESTORE_BAND_PARAMS];
    } restore_bands[VJLINK_NUM_BANDS];
    volatile bool    restore_bands_pending;

    /* Effects to compile ahead of use (pads, bands, Auto-VJ), one per
     * rendered frame, so a live switch doesn't hitch on the shader
     * compile. Guarded by `mutex`. */
#define VJLINK_PREWARM_MAX 96
    char             prewarm_ids[VJLINK_PREWARM_MAX][64];
    volatile int     prewarm_count;

    /* WebSocket -> debug overlay override (like transparent_bg) */
    volatile bool    pending_debug_overlay;
    volatile bool    debug_overlay_pending;

    /* LFO values (updated on render thread) */
    float            lfo_values[VJLINK_NUM_LFOS];

    /* Elapsed time for shaders (tick-based accumulation, no wrapping).
     * Accumulated in double: summing ~16 ms steps into a float lost
     * precision after a few hours (time ran several % too slow and
     * jittered). elapsed_time is the float copy handed to shaders. */
    double           elapsed_time_d;
    float            elapsed_time;
    /* Effect clock scaled by the SPEED macro (0.25x .. 4x). Used as
     * `time` for shaders that do not read macro_speed themselves. */
    double           fx_time_d;
    float            fx_time;
    uint64_t         last_tick_frame_ts; /* dedupe ticks of multiple sources */

    /* GPU capability info */
    int              gpu_quality;      /* 0=low, 1=medium, 2=high */
    bool             gpu_supports_float_tex;
    bool             gpu_checked;

    /* Logo textures (up to 3 user-selectable images) */
    gs_texture_t    *logo_texture;     /* logo_tex — primary */
    gs_texture_t    *logo_texture2;    /* logo_tex2 — secondary */
    gs_texture_t    *logo_texture3;    /* logo_tex3 — tertiary */

    /* WebSocket -> logo path override (slot 0,1,2) */
    char             pending_logo_path[512];
    char             pending_logo_path2[512];
    char             pending_logo_path3[512];
    volatile bool    logo_pending;
    volatile bool    logo_pending2;
    volatile bool    logo_pending3;
	/* Baked 3D logo, copied to the graphics thread by the compositor source. */
	char             pending_logo_mesh_path[512];
	char             logo_mesh_path[512];
	volatile bool    logo_mesh_pending;

    /* WebSocket -> transparent bg override */
    bool             pending_transparent_bg;
    volatile bool    transparent_bg_pending;

    /* Pointers to active subsystems (set by compositor source) */
    struct vjlink_band_effects    *active_band_fx;
    /* Band FX performance controls (Web UI): master switch, mute bits per
     * band, solo band (-1 = none) and test-fire deadlines (os_gettime_ns) */
    volatile bool                  band_fx_master_on;
    volatile uint32_t              band_fx_mute_mask;
    volatile int                   band_fx_solo;
    volatile uint64_t              band_fx_test_until_ns[4];
    struct vjlink_source_triggers *active_source_triggers;
    struct vjlink_media_layers    *active_media_layers;

    /* Control-thread -> audio-thread TapBPM handoff. */
    struct vjlink_manual_bpm_mailbox manual_bpm_mailbox;

    /* WebSocket -> Compositor effect override */
    char             pending_effect[64];
    volatile bool    effect_pending;
    /* Beat quantize for the pending effect:
     *   0 = immediate, 1 = on next beat, 4 = on next bar (4 beats),
     *   8 = on next 2 bars. Cleared on apply. */
    volatile int     pending_effect_quantize;
    /* Beat counter snapshot when the request arrived; used to wait
     * until (snapshot + quantize) boundary. */
    volatile uint32_t pending_effect_beat_anchor;
    /* os_gettime_ns() when the pending effect was requested (timeout) */
    volatile uint64_t pending_effect_since_ns;

    /* Shader compile error log (last 8 entries, ring buffer) */
    char             shader_errors[8][256];
    volatile int     shader_error_write;     /* next write index */
    volatile int     shader_error_count;     /* total errors logged */

    /* Pending effect chain replacement (applied on render thread) */
    struct {
        char  effect_id[64];
        int   blend_mode;
        float blend_alpha;
    } pending_chain[8];
    volatile int     pending_chain_count;
    volatile bool    pending_chain_replace;
    int              active_preset_index;
    char             active_effect_id[64]; /* current effect for UI sync */
    float            band_sensitivity[4]; /* user gain per band, default 1.0 */
    float            audio_master_gain;    /* global gain before band normalize */
    float            audio_fall_rate;      /* smoothed band decay/fall speed */
    float            audio_attack_rate;    /* AudioLink response rise speed */
    float            audio_release_rate;   /* AudioLink response fall speed */
    float            audio_raw_mix;        /* 0=smoothed, 1=raw transient response */
    float            kick_onset_threshold; /* bass transient threshold */
    float            snare_onset_threshold;/* low/high-mid transient threshold */
    float            hat_onset_threshold;  /* treble transient threshold */
    float            onset_boost;          /* onset spike multiplier */
    float            beat_gate_beats;      /* beats without kick until the beat stops (0 = never) */
    /* AudioLink crossovers in Hz: low cut, Bass|Low-Mid, Low-Mid|High-Mid,
     * High-Mid|Treble, high cut. Written whole, then the version is bumped;
     * each audio engine re-maps its FFT bins when it sees a new version. */
    float            band_edges_hz[5];
    volatile long    band_edges_version;
    volatile float   audio_sample_rate;    /* of the engine driving the analysis */
    float            peak_decay_rate;      /* peak meter decay per FFT hop */
    char             audio_response_profile[32]; /* raw/punchy/balanced/smooth/manual */
    int              palette_id;           /* 0=Default 1=Hardtechno 2=Rawstyle 3=Acid 4=Cyber 5=Mono */
    float            macro_energy;          /* 0..1 — Performance macro: drives intensity/contrast */
    float            macro_chaos;           /* 0..1 — Performance macro: glitch/noise/distortion */
    float            macro_speed;           /* 0..1 — Performance macro: speed multiplier */
    float            macro_color;           /* 0..1 — Performance macro: hue/saturation shift */
    float            macro_react;           /* 0..1 — scales every effect's own audio reactions: 0 off, 0.5 as designed, 1 double */
    float            strobe_safety_max;     /* 0..1 — Max strobe brightness, 1.0 = no limit */
    float            strobe_rate_limit_hz;  /* 0 = OFF. >0 caps flash_rate/strobe_rate params */
    volatile bool    strobe_rate_limit_pending; /* apply cap to already-active params */

    float            pad_trigger;           /* 0..1 momentary pad signal for shader overlays */
    float            pad_velocity;          /* 0..1 pad pressure/velocity */
    int              pad_index;             /* active performance pad index, -1 when idle */

    /* WebSocket/preset -> Compositor param override (applied on render
     * thread). Guarded by `mutex` together with pending_chain*, use
     * vjlink_queue_param() to add entries. */
#define VJLINK_MAX_PENDING_PARAMS 128
    struct vjlink_pending_param pending_params[VJLINK_MAX_PENDING_PARAMS];
    volatile int     pending_param_count; /* written under mutex */

    /* Last shader compile error (for UI display) */
    char             last_error[512];
    volatile bool    has_error;

    /* Thread synchronization */
    pthread_mutex_t  mutex;
    bool             initialized;
};

/* GPU quality levels */
#define VJLINK_GPU_LOW    0
#define VJLINK_GPU_MEDIUM 1
#define VJLINK_GPU_HIGH   2

/* Get global context (creates on first call) */
struct vjlink_context *vjlink_get_context(void);

/* Initialize / shutdown */
bool vjlink_context_init(void);
void vjlink_context_shutdown(void);

/* Append a shader compile/load error message to the ring buffer.
 * Truncated to 255 chars. Visible in Web UI Diagnostics panel. */
void vjlink_context_log_shader_error(const char *msg);

/* Check GPU capabilities (call once from graphics thread) */
void vjlink_check_gpu_caps(void);

/* Swap audio buffer (called by audio thread after writing) */
void vjlink_audio_buffer_swap(void);

/* Get the read-side audio buffer (for GPU upload) */
float *vjlink_audio_buffer_read(void);

/* No analysis hop for a while (filter disabled, source paused/removed):
 * decay the shared audio values instead of freezing them. Called once
 * per frame from vjlink_tick_time(). */
void vjlink_audio_watchdog(float seconds);

/* Accumulate elapsed time (call from video_tick with delta seconds) */
void vjlink_tick_time(float seconds);

/* Queue a parameter change for chain slot `chain_index`; applied on the
 * render thread. A pending entry for the same slot/param is overwritten
 * so fast slider drags cannot overflow the queue. Thread-safe. */
bool vjlink_queue_param(int chain_index, const char *name, float value);

/* Queue an effect id for background compilation (see prewarm_ids).
 * Thread-safe; duplicates are ignored. */
void vjlink_queue_prewarm(const char *effect_id);

/* Strobe safety helper: clamps known rate params (flash_rate,
 * strobe_rate) to strobe_rate_limit_hz when a limit is active.
 * Returns the possibly clamped value. */
float vjlink_strobe_limit_rate(const char *param_name, float value);

#ifdef __cplusplus
}
#endif
