#ifndef WAVE360_WEB_CAST_H
#define WAVE360_WEB_CAST_H

#include "audio_engine.h"
#include "ftp_server.h"
#include "lyrics.h"
#include "playlists.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	WCAST_CMD_NONE = 0,
	WCAST_CMD_PLAY_PAUSE,
	WCAST_CMD_PLAY,
	WCAST_CMD_PAUSE,
	WCAST_CMD_STOP,
	WCAST_CMD_NEXT,
	WCAST_CMD_PREV,
	WCAST_CMD_SEEK_REL,
	WCAST_CMD_SET_VOLUME,
	WCAST_CMD_SET_EQ,
	WCAST_CMD_TOGGLE_SHUFFLE,
	WCAST_CMD_CYCLE_REPEAT,
	WCAST_CMD_CYCLE_LAYOUT,
	WCAST_CMD_PLAY_PATH,
	WCAST_CMD_PLAY_PLAYLIST,
	WCAST_CMD_RESCAN,
	WCAST_CMD_RELOAD_COVER,
	WCAST_CMD_OPEN_KARAOKE,
	WCAST_CMD_CLOSE_KARAOKE,
	WCAST_CMD_SET_LANGUAGE,
} WebCastCmdType;

typedef struct {
	WebCastCmdType type;
	int ival;
	int ival2;
	float fval;
	char path[BROWSER_MAX_PATH];
} WebCastCommand;

typedef struct {
	bool running;
	bool link_up;
	bool has_ip;
	bool dlna_active;
	char ip_str[32];
	uint16_t port;
	char url_str[64];
	int active_clients;
	uint32_t cast_count;
	uint32_t upload_count;
	uint32_t dlna_count;
	char last_event[96];
	int lang; // 0=PT, 1=EN (v1.6.6)
	int heat_sec; // intense-use estimate seconds (v1.6.6)
	int heat_level; // 0/1/2 (v1.6.6)
} WebCastSnapshot;

typedef struct WebCastServer WebCastServer;

WebCastServer *web_cast_create(AudioEngine *audio);
void web_cast_destroy(WebCastServer *srv);

void web_cast_set_drives(WebCastServer *srv, const FtpDriveMap *drives, int count);
void web_cast_set_lyrics(WebCastServer *srv, LyricsStore *lyrics);
void web_cast_update_ui_state(
	WebCastServer *srv, bool shuffle, int repeat_mode, int layout_mode, const char *active_drive_label,
	int lang, int heat_sec, int heat_level);
void web_cast_update_playlists(WebCastServer *srv, const PlaylistStore *ps);
void web_cast_set_config_drive(WebCastServer *srv, const char *native_root);
int web_cast_load_language(WebCastServer *srv);
bool web_cast_save_language(WebCastServer *srv, int lang);

bool web_cast_start(WebCastServer *srv, uint16_t preferred_port);
void web_cast_stop(WebCastServer *srv);
bool web_cast_is_running(const WebCastServer *srv);

void web_cast_get_snapshot(WebCastServer *srv, WebCastSnapshot *out);
bool web_cast_poll_command(WebCastServer *srv, WebCastCommand *out);

#ifdef __cplusplus
}
#endif

#endif
