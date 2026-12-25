#ifndef WAVE360_COVER_NET_H
#define WAVE360_COVER_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	COVER_NET_MAX_RESULTS = 12,
	COVER_NET_URL_MAX = 256,
	COVER_NET_TEXT_MAX = 96,
	COVER_NET_QUERY_MAX = 128,
	COVER_NET_PATH_MAX = 512,
};

typedef enum {
	COVER_NET_IDLE = 0,
	COVER_NET_SEARCHING = 1,
	COVER_NET_DOWNLOADING = 2,
	COVER_NET_AUTO_FETCHING = 3,
} CoverNetState;

typedef struct {
	char title[COVER_NET_TEXT_MAX];
	char artist[COVER_NET_TEXT_MAX];
	char album[COVER_NET_TEXT_MAX];
	char cover_url[COVER_NET_URL_MAX];    // Primary 500x500 HTTP URL
	char fallback_url[COVER_NET_URL_MAX]; // Fallback 250x250 HTTP URL
	char badge[20];                       // e.g. "500px", "Álbum", "Artista"
} CoverNetResult;

typedef struct {
	CoverNetState state;
	bool online;
	char query[COVER_NET_QUERY_MAX];
	char status_text[112];
	char last_error[112];
	int result_count;
	CoverNetResult results[COVER_NET_MAX_RESULTS];
	uint32_t search_seq;    // Increments whenever a manual search finishes
	uint32_t done_seq;      // Increments whenever a cover is downloaded & saved
	bool last_done_was_auto;
	bool last_done_whole_folder;
	char last_saved_track[COVER_NET_PATH_MAX];
	char last_saved_file[COVER_NET_PATH_MAX];
	char last_saved_label[COVER_NET_TEXT_MAX];
} CoverNetSnapshot;

typedef struct CoverNet CoverNet;

CoverNet *cover_net_create(void);
void cover_net_destroy(CoverNet *cn);

// Build a clean search query from track metadata/filename (strips track numbers, "(Official Video)", etc.)
void cover_net_build_query(
	const char *title, const char *artist, const char *album, const char *path,
	char *out_query, size_t out_cap);

// Queue a manual online cover search (populates snapshot.results[])
void cover_net_request_search(CoverNet *cn, const char *query);

// Queue downloading and saving a chosen result for `target_track_path`
void cover_net_request_download(
	CoverNet *cn, const CoverNetResult *item,
	const char *target_track_path, bool for_whole_folder);

// Queue a silent automatic background cover search + download for a playing track without art
void cover_net_request_auto(
	CoverNet *cn, const char *track_path,
	const char *title, const char *artist, const char *album);

// Copy thread-safe snapshot for the UI / main loop
void cover_net_get_snapshot(CoverNet *cn, CoverNetSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif
