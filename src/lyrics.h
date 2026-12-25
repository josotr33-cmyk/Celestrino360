#ifndef WAVE360_LYRICS_H
#define WAVE360_LYRICS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	LYRICS_MAX_LINES = 256,
	LYRICS_LINE_MAX = 160,
	LYRICS_PATH_MAX = 512,
	LYRICS_RAW_MAX = 32768,
};

typedef struct {
	double time_sec; // >= 0 for synced LRC lines, -1.0 for unsynced plain text
	char text[LYRICS_LINE_MAX];
} LyricLine;

typedef struct {
	bool loaded;
	bool synced;
	bool fetching;
	uint32_t generation;
	char track_path[LYRICS_PATH_MAX];
	char file_path[LYRICS_PATH_MAX];
	char source[48];       // e.g. "USB (.lrc)", "Online (salva)", "Celular (salva)"
	char status_text[112]; // Live status for UI
	int line_count;
	LyricLine lines[LYRICS_MAX_LINES];
} LyricsSnapshot;

typedef struct LyricsStore LyricsStore;

LyricsStore *lyrics_create(void);
void lyrics_destroy(LyricsStore *ls);

// Load local lyrics (.lrc / .txt next to track or in <drive>/Letras/) immediately.
// If auto_online is true and no local file is found, queues a background online fetch.
bool lyrics_load_for_track(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist, const char *album,
	bool auto_online);

// Queue a manual background online search (custom_query optional; uses current track if empty).
void lyrics_request_online_search(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist, const char *custom_query);

// Apply raw LRC/TXT text (e.g. from phone web panel or LRCLIB) immediately and optionally save to <drive>/Letras/.
bool lyrics_set_raw_text(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist,
	const char *raw_text, size_t raw_len,
	const char *source_label, bool save_to_disk,
	char *out_saved_path, size_t out_saved_cap);

// Clear current lyrics (e.g. when playback stops or switches to live radio without track)
void lyrics_clear(LyricsStore *ls);

// Copy thread-safe snapshot for the 60 FPS UI thread
void lyrics_get_snapshot(LyricsStore *ls, LyricsSnapshot *out);

// Copy raw LRC/TXT text for the phone web panel (returns bytes copied)
size_t lyrics_get_raw_text(LyricsStore *ls, char *out, size_t cap);

// Find active line index for playback position (works for both synced LRC and unsynced TXT)
int lyrics_find_active_line(const LyricsSnapshot *snap, double position_sec, double duration_sec);

// Pure helper exposed for unit testing: parse raw LRC/TXT buffer into LyricsSnapshot
bool lyrics_parse_buffer(const char *raw, size_t len, LyricsSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif
