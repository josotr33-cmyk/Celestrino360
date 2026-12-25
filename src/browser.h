#ifndef WAVE360_BROWSER_H
#define WAVE360_BROWSER_H

#include "playlists.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	BROWSER_MAX_DRIVES = 8,
	BROWSER_MAX_PATH = 512,
	BROWSER_MAX_NAME = 160,
	BROWSER_MAX_DEPTH = 16,
	BROWSER_MAX_SCAN_TRACKS = 4096,
	BROWSER_TAG_ARTIST_MAX = 96,
	BROWSER_TAG_GENRE_MAX = 64,
};

typedef enum {
	AUDIO_FMT_NONE = 0,
	AUDIO_FMT_MP3,
	AUDIO_FMT_FLAC,
	AUDIO_FMT_WAV,
	AUDIO_FMT_OGG,
	AUDIO_FMT_PCM,
} AudioFormat;

typedef enum {
	VIEW_FOLDERS = 0,
	VIEW_ALL_SONGS = 1,
	VIEW_ARTISTS = 2,
	VIEW_GENRES = 3,
	VIEW_PLAYLISTS = 4,
	VIEW_MODE_COUNT = 5,
} BrowserViewMode;

typedef enum {
	ENTRY_TRACK = 0,
	ENTRY_DIR = 1,
	ENTRY_ARTIST = 2,
	ENTRY_GENRE = 3,
	ENTRY_PLAYLIST = 4,
	ENTRY_NEW_PLAYLIST = 5,
} BrowserEntryKind;

typedef struct {
	char root[32];  // e.g. "usb0:/"
	char label[32]; // e.g. "USB 1"
	bool available;
} BrowserDrive;

typedef struct {
	char name[BROWSER_MAX_NAME]; // Display name (file, folder, artist, genre, or playlist)
	char path[BROWSER_MAX_PATH]; // Full path (for tracks/dirs/playlists) or group key
	bool is_dir;                 // True for ENTRY_DIR
	BrowserEntryKind kind;
	AudioFormat format;
	int item_count;              // Track count for Artist / Genre / Playlist entries
	int playlist_idx;            // Index in PlaylistStore for ENTRY_PLAYLIST
} BrowserEntry;

typedef struct {
	char path[BROWSER_MAX_PATH];
	int saved_cursor;
} BrowserStackFrame;

typedef struct {
	char artist[BROWSER_TAG_ARTIST_MAX];
	char genre[BROWSER_TAG_GENRE_MAX];
	bool tagged;
} BrowserTrackTags;

// Iterative non-blocking scanner state (keeps minimal DIR* open across the entire app).
typedef struct {
	bool active;
	bool done;
	char drive_root[32];
	char dir_queue[BROWSER_MAX_DEPTH][BROWSER_MAX_PATH];
	void *dir_handles[BROWSER_MAX_DEPTH]; // DIR*
	int depth;
	BrowserEntry *tracks;
	int count;
	int capacity;
	int dirs_visited;
} BrowserScanner;

// Lazy incremental Artist / Genre (Ritmo) tag index + on-drive cache
typedef struct {
	BrowserTrackTags *tags;
	int capacity;
	int next_idx;
	int tagged_count;
	bool active;
	bool done;
	bool cache_loaded;
	bool cache_dirty;
	int dirty_since_rebuild;
} BrowserTagIndex;

// Snapshot of the active playback list so LT/RT and auto-advance keep working
// even while the user browses other tabs.
typedef struct {
	char (*paths)[BROWSER_MAX_PATH];
	int count;
	int capacity;
	int current_index;
} BrowserPlayQueue;

typedef struct {
	BrowserDrive drives[BROWSER_MAX_DRIVES];
	int drive_count;
	int active_drive;

	BrowserViewMode view_mode;
	bool flat_mode; // Mirrors (view_mode == VIEW_ALL_SONGS) for compatibility

	// Folder view state
	char current_dir[BROWSER_MAX_PATH];
	BrowserEntry *entries;
	int entry_count;
	int entry_capacity;

	// Dynamic view entries for VIEW_ARTISTS, VIEW_GENRES, VIEW_PLAYLISTS
	BrowserEntry *view_entries;
	int view_count;
	int view_capacity;

	// Sub-level drill-down inside VIEW_ARTISTS / VIEW_GENRES / VIEW_PLAYLISTS
	bool in_group;
	char active_group[BROWSER_MAX_NAME];
	int active_playlist;
	int group_saved_cursor;

	int cursor;
	int scroll_top;

	BrowserStackFrame stack[BROWSER_MAX_DEPTH];
	int stack_depth;

	BrowserScanner scanner;
	BrowserTagIndex tag_index;
	PlaylistStore playlists;
	BrowserPlayQueue queue;
} Browser;

// Detect supported audio extension (case-insensitive)
AudioFormat browser_detect_format(const char *filename);
const char *browser_format_label(AudioFormat fmt);
const char *browser_view_mode_label(BrowserViewMode mode);

void browser_init(Browser *b);
void browser_shutdown(Browser *b);

// Probe mounted Xbox 360 drives (or a custom root list for host testing)
void browser_detect_drives(Browser *b);
void browser_set_custom_drive(Browser *b, const char *root, const char *label);

// Switch active drive index and immediately open its root folder + load its playlists
bool browser_select_drive(Browser *b, int drive_idx);

// Instant lazy folder listing (zero stat(), zero tag I/O)
bool browser_open_dir(Browser *b, const char *dir_path, int initial_cursor);

// Enter selected directory / Artist / Genre / Playlist (returns true if view changed)
bool browser_enter_selected(Browser *b);

// Go up to parent directory or exit Artist / Genre / Playlist drill-down
bool browser_go_up(Browser *b);

// Switch between the 5 view modes (PASTAS, MÚSICAS, ARTISTAS, RITMOS, PLAYLISTS)
void browser_set_view_mode(Browser *b, BrowserViewMode mode);
void browser_set_flat_mode(Browser *b, bool flat);

// Refresh dynamic view list (e.g. after editing playlists)
void browser_refresh_view(Browser *b);

// Non-blocking background maintenance: filesystem scan + incremental tag indexing
void browser_scan_step(Browser *b, int max_steps);
void browser_tag_step(Browser *b, int max_tracks);
void browser_step(Browser *b, int scan_steps, int tag_steps);
void browser_scan_stop(Browser *b);

// Query background indexing status for UI progress display
bool browser_is_indexing(const Browser *b, int *out_done, int *out_total);

// Collect all track paths belonging to a given Artist or Genre group (for batch Add to Playlist)
int browser_collect_group_tracks(
	const Browser *b, BrowserEntryKind group_kind, const char *group_name,
	const char **out_paths, int max_paths);

// Collect all ENTRY_TRACK paths currently visible in the active view (for "Selecionar todos")
int browser_collect_view_tracks(
	const Browser *b,
	const char **out_paths, int max_paths);

// Collect all audio tracks inside dir_path (optionally including subfolders, sorted alphabetically)
int browser_collect_dir_tracks(
	const char *dir_path, bool recursive,
	char (*out_paths)[BROWSER_MAX_PATH], int max_paths);

// Active list accessors
const BrowserEntry *browser_items(const Browser *b, int *out_count);
const BrowserEntry *browser_selected(const Browser *b);

// Cursor navigation with bounds + scroll window tracking
void browser_move_cursor(Browser *b, int delta, int visible_rows);
void browser_set_cursor(Browser *b, int index, int visible_rows);

// Capture current view's audio tracks into the active playback queue
void browser_capture_play_queue(Browser *b);

// Find index of a track by full path in the current view (-1 if not present)
int browser_find_path(const Browser *b, const char *path);

// Pick next/previous audio track path (from playback queue or current view)
const char *browser_pick_next_path(
	Browser *b, const char *current_path, bool shuffle, int repeat_mode, int direction, uint32_t *rng_state);

// Legacy index helper for current view
int browser_pick_next_track(
	const Browser *b, const char *current_path, bool shuffle, int repeat_mode, int direction, uint32_t *rng_state);

#ifdef __cplusplus
}
#endif

#endif
