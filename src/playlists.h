#ifndef WAVE360_PLAYLISTS_H
#define WAVE360_PLAYLISTS_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	PLAYLIST_MAX_COUNT = 32,
	PLAYLIST_MAX_NAME = 64,
	PLAYLIST_MAX_PATH = 512,
};

typedef struct {
	char path[PLAYLIST_MAX_PATH];
	char name[160];
} PlaylistTrack;

typedef struct {
	char name[PLAYLIST_MAX_NAME];
	char file_path[PLAYLIST_MAX_PATH];
	PlaylistTrack *tracks;
	int track_count;
	int track_capacity;
} Playlist;

typedef struct {
	char drive_root[32];
	char dir_path[PLAYLIST_MAX_PATH];
	Playlist lists[PLAYLIST_MAX_COUNT];
	int count;
} PlaylistStore;

void playlists_init(PlaylistStore *ps);
void playlists_shutdown(PlaylistStore *ps);

// Load all .m3u8 / .m3u playlists from <drive_root>Wave360_Playlists/
void playlists_load_drive(PlaylistStore *ps, const char *drive_root);

// Find playlist by name (case-insensitive), returns index or -1
int playlists_find(const PlaylistStore *ps, const char *name);

// Suggest next free name like "Playlist 1", "Playlist 2", ...
void playlists_next_default_name(const PlaylistStore *ps, char *out, size_t cap);

// Create a new empty playlist (returns index >= 0 on success, -1 on failure)
int playlists_create(PlaylistStore *ps, const char *raw_name);

// Add one track (returns 1 = added, 0 = already present, -1 = error)
int playlists_add_track(PlaylistStore *ps, int pl_idx, const char *track_path);
int playlists_add_track_opts(PlaylistStore *ps, int pl_idx, const char *track_path, bool allow_duplicates);

// Add multiple tracks in one disk write (returns number of newly added tracks)
int playlists_add_tracks_batch(PlaylistStore *ps, int pl_idx, const char *const *paths, int count);
int playlists_add_tracks_batch_opts(PlaylistStore *ps, int pl_idx, const char *const *paths, int count, bool allow_duplicates);

// Count how many paths from the given array already exist in playlist pl_idx
int playlists_count_duplicates(const PlaylistStore *ps, int pl_idx, const char *const *paths, int count);

// Remove track by index and persist immediately
bool playlists_remove_track(PlaylistStore *ps, int pl_idx, int track_idx);

// Delete playlist file from drive and remove from store
bool playlists_delete(PlaylistStore *ps, int pl_idx);

#ifdef __cplusplus
}
#endif

#endif
