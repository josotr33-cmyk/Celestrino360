#ifndef WAVE360_METADATA_H
#define WAVE360_METADATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	META_TEXT_MAX = 160,
	META_ART_SIZE = 256,
};

typedef struct {
	char title[META_TEXT_MAX];
	char artist[META_TEXT_MAX];
	char album[META_TEXT_MAX];
	char genre[META_TEXT_MAX];
	bool has_art;
	// 256x256 0xAARRGGBB pixels ready for xsdk_texture_upload (NULL if !has_art)
	uint32_t *art_argb;
	// Dominant vibrant accent color (0..1) extracted from album art or default emerald
	float accent_r;
	float accent_g;
	float accent_b;
} TrackMetadata;

void metadata_init_default(TrackMetadata *meta, const char *path);
void metadata_free(TrackMetadata *meta);

// Extract tags + embedded/folder album art for a single audio track (runs off UI thread).
void metadata_load(TrackMetadata *meta, const char *path);

// Extract tags + embedded album art directly from an in-memory audio buffer (used for Wi-Fi RAM Cast).
void metadata_load_memory(TrackMetadata *meta, const uint8_t *data, size_t len, const char *display_name);

// Apply OGG Vorbis comment strings (TITLE=, ARTIST=, ALBUM=, GENRE=) if already opened by decoder
void metadata_apply_vorbis_comments(TrackMetadata *meta, char **comment_list, int comment_count);

// Ultra-lightweight tag peeker for Artist / Genre (Ritmo) indexing:
// skips album art frames via lseek, never decodes images, and applies smart filename/folder fallbacks.
void metadata_peek_tags(const char *path, char *out_artist, size_t artist_cap, char *out_genre, size_t genre_cap);

// Canonicalize a raw genre string (accents/case folded, synonyms mapped to one
// short label). Returns false for empty/generic values so callers can infer.
bool metadata_canonical_genre(const char *raw, char *out, size_t cap);
// Infer a genre from folder/path names only (no file read); empty if no clue.
void metadata_infer_genre_from_path(const char *path, char *out, size_t cap);
// Fallback label for untagged tracks: "Sem Ritmo · <pasta>" (or plain if root).
void metadata_genre_fallback_label(const char *path, char *out, size_t cap);

// Returns true if filename ends with .jpg, .jpeg, .png, .bmp, or .gif (case-insensitive)
bool metadata_is_image_filename(const char *name);

// Build a deterministic FATX-safe (<= 36 chars) cover filename stem for `track_path`.
void metadata_make_cover_key(const char *track_path, char *out_stem, size_t cap);

// Refresh ONLY cover art & accent color for an already-loaded TrackMetadata (used after FTP upload / Cover Picker / Online download)
bool metadata_reload_cover(TrackMetadata *meta, const char *track_path);

// Copy an uploaded cover image (e.g. from /Capas/) to become the active cover for `track_path`
// (for_whole_folder=false -> <drive>/Capas/<SafeKey>.<ext>, for_whole_folder=true -> <TrackDir>/capa.<ext>)
bool metadata_assign_cover_file(
	const char *src_image_path, const char *track_path, bool for_whole_folder,
	char *out_dst_path, size_t out_cap);

// Validate and save raw image bytes (e.g. downloaded from the internet) as the active cover for `track_path`
bool metadata_save_cover_bytes(
	const uint8_t *img_data, size_t img_len, const char *ext,
	const char *track_path, bool for_whole_folder,
	char *out_dst_path, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif
