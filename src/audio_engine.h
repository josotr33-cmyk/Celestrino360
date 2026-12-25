#ifndef WAVE360_AUDIO_ENGINE_H
#define WAVE360_AUDIO_ENGINE_H

#include "browser.h"
#include "metadata.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	AUDIO_OUT_RATE = 48000,
	AUDIO_SPECTRUM_BANDS = 24,
	// 4.0 seconds of stereo 48 kHz float PCM ring buffer (~1.5 MB)
	AUDIO_RING_FRAMES = 192000,
	AUDIO_EQ_PRESET_COUNT = 12,
};

typedef enum {
	AUDIO_STATE_STOPPED = 0,
	AUDIO_STATE_LOADING,
	AUDIO_STATE_PLAYING,
	AUDIO_STATE_PAUSED,
	AUDIO_STATE_ERROR,
} AudioState;

typedef struct {
	const char *name;
	float low_db;
	float mid_db;
	float high_db;
} EqPreset;

typedef struct {
	AudioState state;
	AudioFormat format;
	uint32_t sample_rate;
	uint32_t channels;
	double position_sec;
	double duration_sec;
	float volume;         // 0.0 .. 1.0
	int eq_preset;        // 0 .. AUDIO_EQ_PRESET_COUNT - 1
	int buffer_fill_pct;  // 0 .. 100
	uint32_t track_finished_seq;
	uint32_t meta_generation;
	char current_path[BROWSER_MAX_PATH];
	char error_msg[128];
	bool is_live_stream;
	char source_label[32];

	// Copy of metadata strings + accent color for UI thread
	char title[META_TEXT_MAX];
	char artist[META_TEXT_MAX];
	char album[META_TEXT_MAX];
	char genre[META_TEXT_MAX];
	bool has_art;
	float accent_r;
	float accent_g;
	float accent_b;

	// Live 24-band visualizer + ambient energy
	float spectrum[AUDIO_SPECTRUM_BANDS];
	float peaks[AUDIO_SPECTRUM_BANDS];
	float bass_energy;
	float mid_energy;

	// Live Karaoke mixer state
	bool karaoke_enabled;
	bool mic_active;
	float mic_level;         // 0.0 .. 1.0 RMS VU meter
	uint32_t mic_rx_pkts;    // total audio packets received from phone mic
	float karaoke_music_vol; // 0.0 .. 1.0
	float karaoke_mic_vol;   // 0.0 .. 1.8
	int karaoke_vocal_cut;   // 0 = Off, 1 = Suave, 2 = Forte
	int karaoke_echo_level;  // 0 = Off, 1 = Suave, 2 = Médio, 3 = Palco
	// Karaoke accompaniment (v1.6.3): mic-driven beat pulse + smooth music ducking
	bool karaoke_accomp;        // full accompaniment on/off (visual pulse follows mic)
	bool karaoke_duck;          // smooth music ducking while singing on/off
	int karaoke_duck_depth;     // 0..100 (% of max ducking; 50 = about -6 dB at full mic)
	int karaoke_sensitivity;    // 0..100 (% mic sensitivity; 50 = default threshold)
	float karaoke_duck_gain;    // live smoothed ducking gain 0..1 (1 = music at full volume)
	// Karaoke music sync shift (v1.6.4): -2000..+2000 ms. Positive = music delayed
	// (waits behind the voice); negative = music advanced (skips ahead). Default 0.
	// Lyrics + beat pulse follow the shifted (heard) music position automatically.
	int karaoke_music_shift_ms;
	// Up to 4 simultaneous phone microphones (v1.6.4): one per cellphone that
	// opens the Karaoke tab and turns its own mic on. Index 0 keeps the legacy
	// single-mic volume (karaoke_mic_vol) for full backward compatibility.
	bool mic_chan_active[4];   // channel has a live connection right now
	float mic_chan_level[4];   // 0.0 .. 1.0 RMS VU meter per channel
	float mic_chan_vol[4];     // 0.0 .. 1.8 volume per channel (0 mirrors karaoke_mic_vol)
	uint32_t mic_chan_pkts[4]; // packets received per channel
} AudioSnapshot;

typedef struct AudioEngine AudioEngine;

const EqPreset *audio_eq_preset_info(int index);

AudioEngine *audio_engine_create(void);
void audio_engine_destroy(AudioEngine *eng);

// Start background decoder + XAudio feeder threads (Xbox 360 target)
bool audio_engine_start(AudioEngine *eng);
void audio_engine_stop_threads(AudioEngine *eng);

// Non-blocking playback controls (called from UI thread)
void audio_engine_play(AudioEngine *eng, const char *path);
void audio_engine_play_memory(
	AudioEngine *eng, uint8_t *owned_buf, size_t len, AudioFormat fmt,
	const char *display_name, const char *artist_opt);
void audio_engine_play_url(
	AudioEngine *eng, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt);
bool audio_engine_live_start(AudioEngine *eng, const char *title, const char *artist, uint32_t sample_rate);
size_t audio_engine_live_push_s16le(AudioEngine *eng, const uint8_t *pcm_s16le, size_t stereo_frames);
void audio_engine_live_stop(AudioEngine *eng);
void audio_engine_reload_art(AudioEngine *eng);
void audio_engine_toggle_pause(AudioEngine *eng);
void audio_engine_set_paused(AudioEngine *eng, bool paused);
void audio_engine_stop(AudioEngine *eng);
void audio_engine_seek_relative(AudioEngine *eng, double delta_sec);
void audio_engine_set_volume(AudioEngine *eng, float volume_0_to_1);
void audio_engine_adjust_volume(AudioEngine *eng, float delta);
void audio_engine_set_eq_preset(AudioEngine *eng, int preset_idx);
void audio_engine_cycle_eq(AudioEngine *eng);

// Real-time Karaoke microphone mixer & DSP controls
void audio_engine_karaoke_set_enabled(AudioEngine *eng, bool enabled);
void audio_engine_karaoke_set_music_vol(AudioEngine *eng, float vol_0_to_1);
void audio_engine_karaoke_set_mic_vol(AudioEngine *eng, float vol_0_to_18);
void audio_engine_karaoke_set_vocal_cut(AudioEngine *eng, int mode_0_to_2);
void audio_engine_karaoke_set_echo(AudioEngine *eng, int level_0_to_3);
void audio_engine_karaoke_set_accomp(AudioEngine *eng, bool enabled);
void audio_engine_karaoke_set_duck(AudioEngine *eng, bool enabled);
void audio_engine_karaoke_set_duck_depth(AudioEngine *eng, int pct_0_to_100);
void audio_engine_karaoke_set_sensitivity(AudioEngine *eng, int pct_0_to_100);
void audio_engine_karaoke_set_music_shift(AudioEngine *eng, int ms_m2000_p2000);
// Multi-microphone (v1.6.4): acquire a free mic channel for a new phone
// connection (returns 0..3, or -1 when all 4 are busy). Channel 0 is the legacy
// slot. Release when that phone disconnects; other channels are untouched.
int audio_engine_karaoke_mic_acquire(AudioEngine *eng);
bool audio_engine_karaoke_mic_reserve_chan(AudioEngine *eng, int chan); // re-mark one slot as owned (v1.6.4 race fix)
void audio_engine_karaoke_mic_release(AudioEngine *eng, int chan);
void audio_engine_karaoke_set_mic_chan_vol(AudioEngine *eng, int chan, float vol_0_to_18);
size_t audio_engine_karaoke_push_mic_s16le_chan(
	AudioEngine *eng, int chan, const uint8_t *mono_s16le, size_t samples, uint32_t sample_rate);
void audio_engine_karaoke_mic_stop_chan(AudioEngine *eng, int chan);
size_t audio_engine_karaoke_push_mic_s16le(AudioEngine *eng, const uint8_t *mono_s16le, size_t samples, uint32_t sample_rate);
void audio_engine_karaoke_mic_stop(AudioEngine *eng);
const char *audio_karaoke_vocal_cut_label(int mode);
const char *audio_karaoke_echo_label(int level);

// Thread-safe snapshot for the 60 FPS UI thread
void audio_engine_get_snapshot(AudioEngine *eng, AudioSnapshot *out);

// Copy the 256x256 0xAARRGGBB album cover if meta_generation changed (returns true if copied)
bool audio_engine_copy_art(AudioEngine *eng, uint32_t *dst_256x256, uint32_t *out_generation);

#ifdef WAVE360_HOST_TEST
// Synchronous decode + DSP frame step for host unit testing
bool audio_engine_host_open_sync(AudioEngine *eng, const char *path);
bool audio_engine_host_open_memory_sync(
	AudioEngine *eng, uint8_t *owned_buf, size_t len, AudioFormat fmt,
	const char *display_name, const char *artist_opt);
bool audio_engine_host_open_url_sync(
	AudioEngine *eng, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt);
size_t audio_engine_host_decode_step(AudioEngine *eng);
size_t audio_engine_host_pull_frame(AudioEngine *eng, float out_left[256], float out_right[256]);
#endif

#ifdef __cplusplus
}
#endif

#endif
