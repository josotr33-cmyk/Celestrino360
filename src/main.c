#include "audio_engine.h"
#include "browser.h"
#include "cover_net.h"
#include "ftp_server.h"
#include "lyrics.h"
#include "metadata.h"
#include "qrcode.h"
#include "ui_gpu.h"
#include "web_cast.h"

#include "xsdk/kernel.h"
#include "xsdk/thread.h"
#include "xsdk/xam.h"

#include <dirent.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// Pending playlist addition target (single track OR entire Artist/Genre group)
typedef enum {
	PL_SCOPE_SINGLE_TRACK = 0, // Single highlighted track
	PL_SCOPE_GROUP,            // Entire highlighted Artist or Genre
	PL_SCOPE_VIEW_ALL,         // All visible tracks in the current list ("Selecionar todos")
	PL_SCOPE_SELECTED_FOLDER,  // Highlighted subfolder (+ subfolders recursively)
	PL_SCOPE_CURRENT_FOLDER,   // Current open folder (+ subfolders recursively)
	PL_SCOPE_LIBRARY_ALL,      // Entire scanned USB library ("Selecionar todos")
} PlaylistScopeKind;

typedef struct {
	bool active;
	BrowserEntryKind kind;     // Original selected entry kind
	char path[BROWSER_MAX_PATH];
	char name[BROWSER_MAX_NAME];
	char current_dir[BROWSER_MAX_PATH];
	int view_track_count;
	int scope_count;
	int scope_idx;
	PlaylistScopeKind scopes[3];
	int target_pl_idx;
} PendingPlaylistTarget;

// Non-blocking Xbox 360 on-screen keyboard state for naming a new playlist
typedef enum {
	KB_MODE_PLAYLIST = 0,
	KB_MODE_COVER_SEARCH = 1,
	KB_MODE_LYRICS_SEARCH = 2,
} KeyboardMode;

typedef struct {
	bool active;
	KeyboardMode mode;
	bool add_pending_after; // Also add PendingPlaylistTarget once created
	XAM_OVERLAPPED ov;
	uint16_t title_u16[48];
	uint16_t desc_u16[80];
	uint16_t def_u16[COVER_NET_QUERY_MAX];
	uint16_t out_u16[COVER_NET_QUERY_MAX];
} KeyboardPrompt;

enum {
	AUTO_COVER_CACHE_MAX = 128,
};

typedef struct {
	char paths[AUTO_COVER_CACHE_MAX][BROWSER_MAX_PATH];
	int count;
	int next_slot;
} AutoCoverTriedCache;

static bool auto_cover_was_tried(const AutoCoverTriedCache *c, const char *path)
{
	if (!c || !path || !path[0])
		return true;
	for (int i = 0; i < c->count; i++) {
		if (strcmp(c->paths[i], path) == 0)
			return true;
	}
	return false;
}

static void auto_cover_mark_tried(AutoCoverTriedCache *c, const char *path)
{
	if (!c || !path || !path[0])
		return;
	if (auto_cover_was_tried(c, path))
		return;
	snprintf(c->paths[c->next_slot], sizeof(c->paths[c->next_slot]), "%s", path);
	c->next_slot = (c->next_slot + 1) % AUTO_COVER_CACHE_MAX;
	if (c->count < AUTO_COVER_CACHE_MAX)
		c->count++;
}

static void show_toast(UiAppState *app, const char *msg)
{
	snprintf(app->toast_text, sizeof(app->toast_text), "%s", msg);
	app->toast_timer = 3.0f;
}

// v1.6.6 thermal estimate: xsdk exposes no temperature sensor API, so heat is
// estimated from intense-use time (playing music or live mic). Thresholds are
// conservative (15 min / 40 min). Structure is sensor-ready: replace the
// accumulator in main() with a verified sensor reading later without UI changes.
enum {
	HEAT_WARN1_SEC = 15 * 60,
	HEAT_WARN2_SEC = 40 * 60,
};

static void apply_language(UiAppState *app, WebCastServer *web_cast, int lang, bool save)
{
	app->lang = (lang == 1) ? 1 : 0;
	ui_set_language(app->lang);
	if (web_cast && save)
		(void)web_cast_save_language(web_cast, app->lang);
}

static void utf8_to_utf16(const char *src, uint16_t *dst, size_t dst_chars)
{
	if (!dst || dst_chars == 0)
		return;
	size_t o = 0;
	const uint8_t *p = (const uint8_t *)src;
	while (p && *p && o + 1 < dst_chars) {
		uint32_t cp = 0;
		if (*p < 0x80) {
			cp = *p++;
		} else if ((*p & 0xE0) == 0xC0 && p[1]) {
			cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
			p += 2;
		} else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
			cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
			p += 3;
		} else {
			p++;
			continue;
		}
		if (cp <= 0xFFFF)
			dst[o++] = (uint16_t)cp;
	}
	dst[o] = 0;
}

static void utf16_to_utf8(const uint16_t *src, char *dst, size_t dst_cap)
{
	if (!dst || dst_cap == 0)
		return;
	size_t o = 0;
	for (size_t i = 0; src && src[i]; i++) {
		uint32_t cp = src[i];
		if (cp < 0x80) {
			if (o + 2 > dst_cap) break;
			dst[o++] = (char)cp;
		} else if (cp < 0x800) {
			if (o + 3 > dst_cap) break;
			dst[o++] = (char)(0xC0 | (cp >> 6));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		} else {
			if (o + 4 > dst_cap) break;
			dst[o++] = (char)(0xE0 | (cp >> 12));
			dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		}
	}
	dst[o] = '\0';
}

static bool read_any_controller(INPUT_STATE *out, uint32_t *out_port)
{
	for (uint32_t port = 0; port < 4; port++) {
		if (XamInputGetState(port, 0, out) == ERROR_SUCCESS) {
			if (out_port)
				*out_port = port;
			return true;
		}
	}
	memset(out, 0, sizeof(*out));
	return false;
}

static void sync_ftp_drives(FtpServer *ftp, const Browser *browser)
{
	if (!ftp || !browser)
		return;
	FtpDriveMap maps[FTP_MAX_DRIVES];
	int n = 0;
	for (int d = 0; d < browser->drive_count && n < FTP_MAX_DRIVES; d++) {
		// Compact drive label ("USB 1" -> "USB1") so Android FTP clients see clean paths
		size_t o = 0;
		for (const char *p = browser->drives[d].label; *p && o + 1 < sizeof(maps[n].label); p++) {
			if (*p != ' ')
				maps[n].label[o++] = *p;
		}
		maps[n].label[o] = '\0';
		if (!maps[n].label[0])
			snprintf(maps[n].label, sizeof(maps[n].label), "DRIVE%d", d + 1);
		snprintf(maps[n].native, sizeof(maps[n].native), "%s", browser->drives[d].root);
		n++;
	}
	ftp_server_set_drives(ftp, maps, n);
}

static void sync_web_cast_drives(WebCastServer *wc, const Browser *browser)
{
	if (!wc || !browser)
		return;
	FtpDriveMap maps[FTP_MAX_DRIVES];
	int n = 0;
	for (int d = 0; d < browser->drive_count && n < FTP_MAX_DRIVES; d++) {
		size_t o = 0;
		for (const char *p = browser->drives[d].label; *p && o + 1 < sizeof(maps[n].label); p++) {
			if (*p != ' ')
				maps[n].label[o++] = *p;
		}
		maps[n].label[o] = '\0';
		if (!maps[n].label[0])
			snprintf(maps[n].label, sizeof(maps[n].label), "DRIVE%d", d + 1);
		snprintf(maps[n].native, sizeof(maps[n].native), "%s", browser->drives[d].root);
		n++;
	}
 	web_cast_set_drives(wc, maps, n);
	// v1.6.6: keep language file on the active drive root
	if (browser->active_drive >= 0 && browser->active_drive < browser->drive_count)
		web_cast_set_config_drive(wc, browser->drives[browser->active_drive].root);
}

static void ensure_capas_folder(const Browser *browser)
{
	if (!browser || browser->drive_count <= 0)
		return;
	int d = browser->active_drive;
	if (d < 0 || d >= browser->drive_count)
		d = 0;
	char dir[96];
	snprintf(dir, sizeof(dir), "%sCapas", browser->drives[d].root);
	(void)mkdir(dir, 0777);
}

static void add_covers_from_dir(UiAppState *app, const char *dir_path, const char *source_lbl)
{
	if (!app || !app->covers || !dir_path || !dir_path[0])
		return;
	DIR *d = opendir(dir_path);
	if (!d)
		return;

	size_t dl = strlen(dir_path);
	bool has_sep = (dl > 0 && (dir_path[dl - 1] == '/' || dir_path[dl - 1] == '\\'));

	struct dirent *de;
	while ((de = readdir(d)) != NULL && app->cover_count < UI_MAX_COVERS) {
		if (de->d_name[0] == '.' || !metadata_is_image_filename(de->d_name))
			continue;
		char full[512];
		snprintf(full, sizeof(full), "%s%s%s", dir_path, has_sep ? "" : "/", de->d_name);

		// Avoid duplicates if target folder == drive root
		bool dup = false;
		for (int i = 0; i < app->cover_count; i++) {
			if (strcasecmp(app->covers[i].full_path, full) == 0) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;

		UiCoverCandidate *c = &app->covers[app->cover_count++];
		snprintf(c->name, sizeof(c->name), "%s", de->d_name);
		snprintf(c->source, sizeof(c->source), "%s", source_lbl);
		snprintf(c->full_path, sizeof(c->full_path), "%s", full);
	}
	closedir(d);
}

static void scan_cover_candidates(UiAppState *app, const Browser *browser, const AudioSnapshot *snap)
{
	if (!app || !app->covers)
		return;
	app->cover_count = 0;
	app->cover_target_path[0] = '\0';
	app->cover_target_title[0] = '\0';

	// Target priority: (1) currently playing track, (2) currently highlighted track in browser
	if (snap && snap->current_path[0]) {
		snprintf(app->cover_target_path, sizeof(app->cover_target_path), "%s", snap->current_path);
		snprintf(app->cover_target_title, sizeof(app->cover_target_title), "%s",
			snap->title[0] ? snap->title : snap->current_path);
	} else {
		const BrowserEntry *sel = browser_selected(browser);
		if (sel && sel->kind == ENTRY_TRACK) {
			snprintf(app->cover_target_path, sizeof(app->cover_target_path), "%s", sel->path);
			snprintf(app->cover_target_title, sizeof(app->cover_target_title), "%s", sel->name);
		}
	}

	if (browser && browser->drive_count > 0) {
		int d = browser->active_drive;
		if (d < 0 || d >= browser->drive_count) d = 0;
		char capas_dir[96];
		snprintf(capas_dir, sizeof(capas_dir), "%sCapas", browser->drives[d].root);
		(void)mkdir(capas_dir, 0777);
		add_covers_from_dir(app, capas_dir, "Capas");
	}

	// Scan current target track's folder
	if (app->cover_target_path[0]) {
		const char *sl = strrchr(app->cover_target_path, '/');
		const char *bsl = strrchr(app->cover_target_path, '\\');
		if (bsl && (!sl || bsl > sl)) sl = bsl;
		if (sl) {
			char tdir[512];
			size_t dl = (size_t)(sl - app->cover_target_path) + 1;
			if (dl < sizeof(tdir)) {
				memcpy(tdir, app->cover_target_path, dl);
				tdir[dl] = '\0';
				add_covers_from_dir(app, tdir, "Pasta");
			}
		}
	}

	// Also scan active drive root
	if (browser && browser->drive_count > 0) {
		int d = browser->active_drive;
		if (d < 0 || d >= browser->drive_count) d = 0;
		add_covers_from_dir(app, browser->drives[d].root, "Raiz");
	}

	if (app->modal_cursor >= app->cover_count)
		app->modal_cursor = app->cover_count > 0 ? app->cover_count - 1 : 0;
	if (app->modal_cursor < 0)
		app->modal_cursor = 0;
	if (app->modal_scroll > app->modal_cursor)
		app->modal_scroll = app->modal_cursor;
}

static void refresh_active_library(Browser *browser, FtpServer *ftp, WebCastServer *web_cast, AudioEngine *audio)
{
	if (!browser)
		return;
	if (browser->drive_count == 0) {
		browser_detect_drives(browser);
		sync_ftp_drives(ftp, browser);
		sync_web_cast_drives(web_cast, browser);
	} else {
		int cur_drive = browser->active_drive;
		BrowserViewMode saved_mode = browser->view_mode;
		char saved_dir[BROWSER_MAX_PATH];
		snprintf(saved_dir, sizeof(saved_dir), "%s", browser->current_dir);
		int saved_cursor = browser->cursor;

		browser_select_drive(browser, cur_drive);
		sync_ftp_drives(ftp, browser);
		sync_web_cast_drives(web_cast, browser);
		if (saved_mode == VIEW_FOLDERS && saved_dir[0]) {
			browser_open_dir(browser, saved_dir, saved_cursor);
		} else {
			browser_set_view_mode(browser, saved_mode);
		}
	}
	if (web_cast)
		web_cast_update_playlists(web_cast, &browser->playlists);
	if (audio)
		audio_engine_reload_art(audio);
}

static void refresh_playlist_modal_labels(const Browser *browser, UiAppState *app, const PendingPlaylistTarget *target)
{
	if (!app || !target)
		return;
	app->modal_pl_scope_count = target->scope_count;
	app->modal_pl_scope_idx = target->scope_idx;
	for (int i = 0; i < target->scope_count && i < 3; i++) {
		switch (target->scopes[i]) {
		case PL_SCOPE_SINGLE_TRACK:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]), "Só esta música");
			break;
		case PL_SCOPE_GROUP:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]),
				target->kind == ENTRY_ARTIST ? "Este artista" : "Este ritmo");
			break;
		case PL_SCOPE_VIEW_ALL:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]), "Selecionar todos");
			break;
		case PL_SCOPE_SELECTED_FOLDER:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]), "Esta pasta");
			break;
		case PL_SCOPE_CURRENT_FOLDER:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]), "Pasta atual (+sub)");
			break;
		case PL_SCOPE_LIBRARY_ALL:
			snprintf(app->modal_pl_scope_labels[i], sizeof(app->modal_pl_scope_labels[i]), "Selecionar todos");
			break;
		}
	}

	PlaylistScopeKind active_scope = target->scopes[target->scope_idx];
	switch (active_scope) {
	case PL_SCOPE_SINGLE_TRACK:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label), "Música: %s", target->name);
		break;
	case PL_SCOPE_GROUP:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label), "%s: %s",
			target->kind == ENTRY_ARTIST ? "Artista" : "Ritmo", target->name);
		break;
	case PL_SCOPE_VIEW_ALL:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label),
			"Selecionar todos: %d músicas desta lista", target->view_track_count);
		break;
	case PL_SCOPE_SELECTED_FOLDER:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label),
			"Pasta: %s (todas as músicas e subpastas)", target->name);
		break;
	case PL_SCOPE_CURRENT_FOLDER:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label),
			"Pasta atual: %s (inclui subpastas)", target->current_dir[0] ? target->current_dir : "USB");
		break;
	case PL_SCOPE_LIBRARY_ALL:
		snprintf(app->modal_target_label, sizeof(app->modal_target_label),
			"Selecionar todos: %d músicas da biblioteca", browser ? browser->scanner.count : 0);
		break;
	}
}

// dup_policy: -1 = ask via modal if duplicates exist; 0 = skip duplicates (play once); 1 = allow duplicates (keep repeated)
static bool apply_pending_to_playlist(
	Browser *browser, UiAppState *app, PendingPlaylistTarget *target, int pl_idx, int dup_policy)
{
	if (!target || !target->active || pl_idx < 0 || pl_idx >= browser->playlists.count)
		return true;
	const char *pl_name = browser->playlists.lists[pl_idx].name;
	char msg[112];
	PlaylistScopeKind scope = (target->scope_idx >= 0 && target->scope_idx < target->scope_count)
	                        ? target->scopes[target->scope_idx]
	                        : PL_SCOPE_SINGLE_TRACK;

	const char *single_arr[1] = { target->path };
	const char **ptrs = NULL;
	char (*dir_paths)[BROWSER_MAX_PATH] = NULL;
	int n = 0;

	if (scope == PL_SCOPE_SINGLE_TRACK) {
		ptrs = single_arr;
		n = target->path[0] ? 1 : 0;
	} else if (scope == PL_SCOPE_GROUP) {
		ptrs = (const char **)malloc((size_t)BROWSER_MAX_SCAN_TRACKS * sizeof(const char *));
		if (ptrs)
			n = browser_collect_group_tracks(browser, target->kind, target->name, ptrs, BROWSER_MAX_SCAN_TRACKS);
	} else if (scope == PL_SCOPE_VIEW_ALL) {
		ptrs = (const char **)malloc((size_t)BROWSER_MAX_SCAN_TRACKS * sizeof(const char *));
		if (ptrs)
			n = browser_collect_view_tracks(browser, ptrs, BROWSER_MAX_SCAN_TRACKS);
	} else if (scope == PL_SCOPE_LIBRARY_ALL) {
		ptrs = (const char **)malloc((size_t)BROWSER_MAX_SCAN_TRACKS * sizeof(const char *));
		if (ptrs) {
			for (int i = 0; i < browser->scanner.count && n < BROWSER_MAX_SCAN_TRACKS; i++) {
				if (browser->scanner.tracks[i].path[0])
					ptrs[n++] = browser->scanner.tracks[i].path;
			}
		}
	} else if (scope == PL_SCOPE_SELECTED_FOLDER || scope == PL_SCOPE_CURRENT_FOLDER) {
		const char *dir = (scope == PL_SCOPE_SELECTED_FOLDER) ? target->path : target->current_dir;
		dir_paths = (char (*)[BROWSER_MAX_PATH])malloc((size_t)BROWSER_MAX_SCAN_TRACKS * BROWSER_MAX_PATH);
		ptrs = (const char **)malloc((size_t)BROWSER_MAX_SCAN_TRACKS * sizeof(const char *));
		if (dir_paths && ptrs) {
			n = browser_collect_dir_tracks(dir, true, dir_paths, BROWSER_MAX_SCAN_TRACKS);
			for (int i = 0; i < n; i++)
				ptrs[i] = dir_paths[i];
		}
	}

	if (n <= 0 || !ptrs) {
		if (ptrs != single_arr)
			free(ptrs);
		free(dir_paths);
		show_toast(app, "Nenhuma música encontrada para adicionar");
		return true;
	}

	int dups = playlists_count_duplicates(&browser->playlists, pl_idx, ptrs, n);
	if (dup_policy < 0 && dups > 0) {
		target->target_pl_idx = pl_idx;
		app->modal_dup_count = dups;
		app->modal_dup_total = n;
		snprintf(app->modal_dup_pl_name, sizeof(app->modal_dup_pl_name), "%s", pl_name);
		if (n == 1)
			snprintf(app->modal_target_label, sizeof(app->modal_target_label), "%s", target->name);
		app->modal_mode = UI_MODAL_CONFIRM_DUPLICATE;
		if (ptrs != single_arr)
			free(ptrs);
		free(dir_paths);
		return false;
	}

	bool allow_dups = (dup_policy > 0);
	int added = playlists_add_tracks_batch_opts(&browser->playlists, pl_idx, ptrs, n, allow_dups);
	if (ptrs != single_arr)
		free(ptrs);
	free(dir_paths);

	if (n == 1) {
		if (added > 0 && allow_dups && dups > 0)
			snprintf(msg, sizeof(msg), "Repetida mantida em: %s", pl_name);
		else if (added > 0)
			snprintf(msg, sizeof(msg), "Adicionada em: %s", pl_name);
		else
			snprintf(msg, sizeof(msg), "Mantida 1 vez em: %s", pl_name);
	} else {
		if (added > 0 && allow_dups && dups > 0)
			snprintf(msg, sizeof(msg), "+%d faixas em: %s (repetidas mantidas)", added, pl_name);
		else if (added > 0 && dups > 0)
			snprintf(msg, sizeof(msg), "+%d novas em: %s (%d repetidas puladas)", added, pl_name, dups);
		else if (added > 0)
			snprintf(msg, sizeof(msg), "+%d faixas em: %s", added, pl_name);
		else
			snprintf(msg, sizeof(msg), "Todas já tocam 1 vez em: %s", pl_name);
	}
	show_toast(app, msg);
	browser_refresh_view(browser);
	return true;
}

static void start_new_playlist_prompt(
	KeyboardPrompt *kb, Browser *browser, UiAppState *app,
	PendingPlaylistTarget *pending, bool add_after, uint32_t pad_port)
{
	char suggested[PLAYLIST_MAX_NAME];
	playlists_next_default_name(&browser->playlists, suggested, sizeof(suggested));

	memset(kb, 0, sizeof(*kb));
	utf8_to_utf16("Nova Playlist", kb->title_u16, sizeof(kb->title_u16) / sizeof(kb->title_u16[0]));
	utf8_to_utf16("Digite o nome da sua playlist:", kb->desc_u16, sizeof(kb->desc_u16) / sizeof(kb->desc_u16[0]));
	utf8_to_utf16(suggested, kb->def_u16, PLAYLIST_MAX_NAME);

	uint32_t user_idx = pad_port;
	uint32_t signed_user = XSDK_XAM_USER_NONE;
	char gamertag[XSDK_XAM_GAMERTAG_BYTES];
	if (xsdk_xam_signed_in_user(&signed_user, gamertag) == ERROR_SUCCESS && signed_user < XSDK_XAM_USERS) {
		user_idx = signed_user;
	}

	uint32_t rc = xsdk_xam_keyboard(
		user_idx, kb->title_u16, kb->desc_u16, kb->def_u16, kb->out_u16, PLAYLIST_MAX_NAME, &kb->ov);

	if (rc == ERROR_IO_PENDING) {
		kb->active = true;
		kb->mode = KB_MODE_PLAYLIST;
		kb->add_pending_after = add_after;
	} else {
		int idx = playlists_create(&browser->playlists, suggested);
		if (idx >= 0) {
			if (add_after && pending && pending->active) {
				(void)apply_pending_to_playlist(browser, app, pending, idx, -1);
			} else {
				char msg[112];
				snprintf(msg, sizeof(msg), "Playlist criada: %s", browser->playlists.lists[idx].name);
				show_toast(app, msg);
				browser_refresh_view(browser);
			}
		} else {
			show_toast(app, "Não foi possível criar playlist no USB");
		}
	}
}

static void start_cover_search_prompt(
	KeyboardPrompt *kb, CoverNet *cover_net, UiAppState *app,
	const char *initial_query, uint32_t pad_port)
{
	memset(kb, 0, sizeof(*kb));
	utf8_to_utf16("Buscar Capa Online (Deezer)", kb->title_u16, sizeof(kb->title_u16) / sizeof(kb->title_u16[0]));
	utf8_to_utf16("Digite o nome da música, artista ou álbum:", kb->desc_u16, sizeof(kb->desc_u16) / sizeof(kb->desc_u16[0]));
	utf8_to_utf16(initial_query ? initial_query : "", kb->def_u16, COVER_NET_QUERY_MAX);

	uint32_t user_idx = pad_port;
	uint32_t signed_user = XSDK_XAM_USER_NONE;
	char gamertag[XSDK_XAM_GAMERTAG_BYTES];
	if (xsdk_xam_signed_in_user(&signed_user, gamertag) == ERROR_SUCCESS && signed_user < XSDK_XAM_USERS) {
		user_idx = signed_user;
	}

	uint32_t rc = xsdk_xam_keyboard(
		user_idx, kb->title_u16, kb->desc_u16, kb->def_u16, kb->out_u16, COVER_NET_QUERY_MAX, &kb->ov);
	if (rc == ERROR_IO_PENDING) {
		kb->active = true;
		kb->mode = KB_MODE_COVER_SEARCH;
		} else if (cover_net && initial_query && initial_query[0]) {
			cover_net_request_search(cover_net, initial_query);
			show_toast(app, "Buscando capas na internet…");
		}
	}

static void start_lyrics_search_prompt(
	KeyboardPrompt *kb, LyricsStore *lyrics, UiAppState *app,
	const AudioSnapshot *snap, const char *initial_query, uint32_t pad_port)
{
	memset(kb, 0, sizeof(*kb));
	utf8_to_utf16("Buscar Letra Sincronizada", kb->title_u16, sizeof(kb->title_u16) / sizeof(kb->title_u16[0]));
	utf8_to_utf16("Digite o nome da música e/ou artista:", kb->desc_u16, sizeof(kb->desc_u16) / sizeof(kb->desc_u16[0]));
	utf8_to_utf16(initial_query ? initial_query : "", kb->def_u16, COVER_NET_QUERY_MAX);

	uint32_t user_idx = pad_port;
	uint32_t signed_user = XSDK_XAM_USER_NONE;
	char gamertag[XSDK_XAM_GAMERTAG_BYTES];
	if (xsdk_xam_signed_in_user(&signed_user, gamertag) == ERROR_SUCCESS && signed_user < XSDK_XAM_USERS) {
		user_idx = signed_user;
	}

	uint32_t rc = xsdk_xam_keyboard(
		user_idx, kb->title_u16, kb->desc_u16, kb->def_u16, kb->out_u16, COVER_NET_QUERY_MAX, &kb->ov);
	if (rc == ERROR_IO_PENDING) {
		kb->active = true;
		kb->mode = KB_MODE_LYRICS_SEARCH;
	} else if (lyrics && initial_query && initial_query[0]) {
		lyrics_request_online_search(lyrics,
			snap ? snap->current_path : "", snap ? snap->title : "", snap ? snap->artist : "",
			initial_query);
		show_toast(app, "Buscando letra sincronizada online…");
	}
}

static void open_online_cover_modal(
	UiAppState *app, const Browser *browser, const AudioSnapshot *snap, CoverNet *cover_net)
{
	ensure_capas_folder(browser);
	app->modal_cursor = 0;
	app->modal_scroll = 0;
	app->cover_target_path[0] = '\0';
	app->cover_target_title[0] = '\0';

	char q[COVER_NET_QUERY_MAX] = {0};
	if (snap && snap->current_path[0]) {
		snprintf(app->cover_target_path, sizeof(app->cover_target_path), "%s", snap->current_path);
		snprintf(app->cover_target_title, sizeof(app->cover_target_title), "%s",
			snap->title[0] ? snap->title : snap->current_path);
		cover_net_build_query(snap->title, snap->artist, snap->album, snap->current_path, q, sizeof(q));
	} else {
		const BrowserEntry *sel = browser_selected(browser);
		if (sel && sel->kind == ENTRY_TRACK) {
			snprintf(app->cover_target_path, sizeof(app->cover_target_path), "%s", sel->path);
			snprintf(app->cover_target_title, sizeof(app->cover_target_title), "%s", sel->name);
			cover_net_build_query(sel->name, NULL, NULL, sel->path, q, sizeof(q));
		}
	}

	app->modal_mode = UI_MODAL_ONLINE_COVER;
	if (cover_net && q[0]) {
		cover_net_request_search(cover_net, q);
	}
}

static void sync_cursor_to_playing_path(Browser *browser, const char *path)
{
	int idx = browser_find_path(browser, path);
	if (idx >= 0)
		browser_set_cursor(browser, idx, UI_VISIBLE_ROWS);
}

int main(void)
{
	(void)xsdk_system_ui_open();

	uint32_t screen_w = 1280, screen_h = 720;
	UiGpu *ui = ui_gpu_open(&screen_w, &screen_h);
	if (!ui)
		return 1;

	Browser browser;
	browser_init(&browser);
	browser_detect_drives(&browser);

	AudioEngine *audio = audio_engine_create();
	if (!audio || !audio_engine_start(audio)) {
		if (audio)
			audio_engine_destroy(audio);
		browser_shutdown(&browser);
		ui_gpu_close(ui);
		return 1;
	}

	FtpServer *ftp = ftp_server_create();
	if (ftp) {
		sync_ftp_drives(ftp, &browser);
	}

	WebCastServer *web_cast = web_cast_create(audio);
		LyricsStore *lyrics = lyrics_create();
		if (web_cast) {
			web_cast_set_lyrics(web_cast, lyrics);
			sync_web_cast_drives(web_cast, &browser);
			web_cast_update_playlists(web_cast, &browser.playlists);
			(void)web_cast_start(web_cast, 8080);
		}

	CoverNet *cover_net = cover_net_create();
	AutoCoverTriedCache *auto_tried = (AutoCoverTriedCache *)calloc(1, sizeof(AutoCoverTriedCache));

	uint32_t *art_staging = (uint32_t *)malloc((size_t)META_ART_SIZE * META_ART_SIZE * sizeof(uint32_t));
	uint32_t uploaded_meta_gen = 0;

	UiAppState app;
	memset(&app, 0, sizeof(app));
	app.repeat_mode = 1; // Default: Repeat All
	app.auto_online_cover = true;
	app.covers = (UiCoverCandidate *)calloc(UI_MAX_COVERS, sizeof(UiCoverCandidate));
	if (web_cast && browser.drive_count > 0 && browser.active_drive >= 0 && browser.active_drive < browser.drive_count)
		web_cast_set_config_drive(web_cast, browser.drives[browser.active_drive].root);
	apply_language(&app, web_cast, web_cast ? web_cast_load_language(web_cast) : 0, false);
	show_toast(&app, ui_t("Celestrino 360 v1.6.6 · BACK: Celular/QR & Karaokê (Ao Vivo)","Celestrino 360 v1.6.6 · BACK: Phone/QR & Karaoke (Live)"));

	PendingPlaylistTarget pending;
	memset(&pending, 0, sizeof(pending));

	KeyboardPrompt kb;
	memset(&kb, 0, sizeof(kb));

	uint32_t last_finished_seq = 0;
	uint32_t last_ftp_upload_seq = 0;
	uint32_t last_ftp_img_seq = 0;
	uint32_t last_cover_search_seq = 0;
	uint32_t last_cover_done_seq = 0;
	uint32_t last_wcast_cast = 0;
		uint32_t last_wcast_dlna = 0;
		uint32_t last_wcast_upload = 0;
		uint32_t last_lyrics_done_seq = 0;
		uint32_t lyrics_loaded_gen = 0;
		float wcast_sync_timer = 0.0f;
	uint32_t rng_state = 0x57563336u;

	uint16_t prev_buttons = 0;
	bool prev_lt = false;
	bool prev_rt = false;
	bool prev_ls_left = false;
	bool prev_ls_right = false;

	int nav_dir_held = 0;
	float nav_repeat_timer = 0.0f;
	float seek_cooldown = 0.0f;
	float vol_toast_cooldown = 0.0f;

	const float dt = 1.0f / 60.0f;
	bool running = true;
	int prev_heat_level = 0;
	uint32_t frame_no = 0;

	while (running) {
		app.time_sec += dt;
		if (app.toast_timer > 0.0f) {
			app.toast_timer -= dt;
			if (app.toast_timer < 0.0f)
				app.toast_timer = 0.0f;
		}
		if (seek_cooldown > 0.0f)
			seek_cooldown -= dt;
		if (vol_toast_cooldown > 0.0f)
			vol_toast_cooldown -= dt;

		// Non-blocking background scan + incremental Artist/Genre tag indexing
		// v1.6.6 thermal: at critical heat, scan less (UI/network load reduction).
		if (app.heat_level >= 2) {
			if ((frame_no & 3u) == 0u)
				browser_step(&browser, 8, 1);
		} else {
			browser_step(&browser, 24, 2);
		}

		// Poll FTP server status and auto-refresh library/covers on new phone uploads
		if (ftp) {
			ftp_server_get_snapshot(ftp, &app.ftp);
			if (app.ftp.image_upload_seq != last_ftp_img_seq) {
				last_ftp_img_seq = app.ftp.image_upload_seq;
				last_ftp_upload_seq = app.ftp.upload_seq;
				audio_engine_reload_art(audio);
				if (app.modal_mode == UI_MODAL_COVER_PICKER) {
					AudioSnapshot tmp_snap;
					audio_engine_get_snapshot(audio, &tmp_snap);
					scan_cover_candidates(&app, &browser, &tmp_snap);
				}
				char msg[112];
				snprintf(msg, sizeof(msg), "Capa recebida: %s (BACK > LB para aplicar)", app.ftp.last_uploaded_name);
				show_toast(&app, msg);
			} else if (app.ftp.upload_seq != last_ftp_upload_seq) {
				last_ftp_upload_seq = app.ftp.upload_seq;
				if (app.ftp.last_uploaded_name[0]) {
					char msg[112];
					snprintf(msg, sizeof(msg), "Recebido via FTP: %s", app.ftp.last_uploaded_name);
					show_toast(&app, msg);
				}
				refresh_active_library(&browser, ftp, web_cast, audio);
			}
		}

		// Poll Wi-Fi Web Cast + UPnP/DLNA server snapshot & QR code generation
		if (web_cast) {
			wcast_sync_timer -= dt;
			if (wcast_sync_timer <= 0.0f) {
				const char *drv_lbl = (browser.drive_count > 0 && browser.active_drive >= 0 &&
				                       browser.active_drive < browser.drive_count)
					? browser.drives[browser.active_drive].label : "USB";
				web_cast_update_ui_state(web_cast, app.shuffle, app.repeat_mode, (int)app.layout_mode, drv_lbl, app.lang, (int)app.heat_sec, app.heat_level);
				web_cast_update_playlists(web_cast, &browser.playlists);
				wcast_sync_timer = 0.5f;
			}
			web_cast_get_snapshot(web_cast, &app.web_cast);
			if (app.web_cast.running && app.web_cast.has_ip && app.web_cast.url_str[0]) {
				if (strcmp(app.qr_encoded_url, app.web_cast.url_str) != 0) {
					app.qr_valid = qrcode_encode_text(app.web_cast.url_str, &app.qr_code);
					snprintf(app.qr_encoded_url, sizeof(app.qr_encoded_url), "%s", app.web_cast.url_str);
				}
			}
			if (app.web_cast.cast_count != last_wcast_cast) {
				last_wcast_cast = app.web_cast.cast_count;
				show_toast(&app, app.web_cast.last_event[0] ? app.web_cast.last_event : "Recebendo música do celular!");
			} else if (app.web_cast.dlna_count != last_wcast_dlna) {
				last_wcast_dlna = app.web_cast.dlna_count;
				show_toast(&app, app.web_cast.last_event[0] ? app.web_cast.last_event : "Stream DLNA conectado!");
			} else if (app.web_cast.upload_count != last_wcast_upload) {
				last_wcast_upload = app.web_cast.upload_count;
				show_toast(&app, app.web_cast.last_event[0] ? app.web_cast.last_event : "Arquivo enviado pelo celular!");
			}
		}

		// Poll Online Cover downloader (Deezer HTTP) and apply newly downloaded covers live
		if (cover_net) {
			cover_net_get_snapshot(cover_net, &app.cover_net);
			if (app.cover_net.search_seq != last_cover_search_seq) {
				last_cover_search_seq = app.cover_net.search_seq;
				if (app.modal_mode == UI_MODAL_ONLINE_COVER) {
					app.modal_cursor = 0;
					app.modal_scroll = 0;
				}
			}
			if (app.cover_net.done_seq != last_cover_done_seq) {
				last_cover_done_seq = app.cover_net.done_seq;
				audio_engine_reload_art(audio);
				if (app.cover_net.last_done_was_auto) {
					show_toast(&app, "Capa baixada automaticamente da internet!");
				} else {
					show_toast(&app, app.cover_net.last_done_whole_folder
						? "Capa online aplicada à pasta toda!"
						: "Capa online aplicada à música!");
					if (app.modal_mode == UI_MODAL_ONLINE_COVER)
							app.modal_mode = UI_MODAL_NONE;
					}
				}
			}

			// Poll Lyrics store snapshot (local .lrc/.txt + online downloads + phone web panel)
			if (lyrics) {
				lyrics_get_snapshot(lyrics, &app.lyrics);
				if (app.lyrics.generation != last_lyrics_done_seq) {
					last_lyrics_done_seq = app.lyrics.generation;
					app.karaoke_manual_line = 0;
					if (app.modal_mode == UI_MODAL_KARAOKE && app.lyrics.status_text[0]) {
						show_toast(&app, app.lyrics.status_text);
					}
				}
			}

		// Poll non-blocking Xbox on-screen keyboard if active
		if (kb.active) {
			uint32_t kb_rc = xsdk_xam_wait(&kb.ov, 0, NULL);
			if (kb_rc != ERROR_IO_INCOMPLETE) {
				kb.active = false;
				if (kb_rc == ERROR_SUCCESS && kb.ov.extended_error == 0) {
					char typed[COVER_NET_QUERY_MAX];
					utf16_to_utf8(kb.out_u16, typed, sizeof(typed));
					if (kb.mode == KB_MODE_COVER_SEARCH) {
							if (typed[0] != '\0' && cover_net) {
								app.modal_cursor = 0;
								app.modal_scroll = 0;
								cover_net_request_search(cover_net, typed);
							}
						} else if (kb.mode == KB_MODE_LYRICS_SEARCH) {
							if (typed[0] != '\0' && lyrics) {
								AudioSnapshot lsnap;
								audio_engine_get_snapshot(audio, &lsnap);
								lyrics_request_online_search(lyrics,
									lsnap.current_path, lsnap.title, lsnap.artist, typed);
								show_toast(&app, "Buscando letra sincronizada online…");
							}
						} else if (typed[0] != '\0') {
						int idx = playlists_find(&browser.playlists, typed);
						if (idx < 0)
							idx = playlists_create(&browser.playlists, typed);
						if (idx >= 0) {
							if (kb.add_pending_after && pending.active) {
								if (apply_pending_to_playlist(&browser, &app, &pending, idx, -1))
									pending.active = false;
							} else {
								char msg[112];
								snprintf(msg, sizeof(msg), "Playlist criada: %s", browser.playlists.lists[idx].name);
								show_toast(&app, msg);
								browser_refresh_view(&browser);
							}
						} else {
							show_toast(&app, "Erro ao criar playlist no USB");
						}
					}
				} else {
					pending.active = false;
				}
			}
		}

		// Snapshot live audio + spectrum state
		AudioSnapshot snap;
		audio_engine_get_snapshot(audio, &snap);

		// v1.6.6 heat estimate: accumulate while under heavy load (music playing
		// or mic live), decay at 2x when idle/paused so breaks help cooling.
		{
			bool heavy = (snap.state == AUDIO_STATE_PLAYING) || snap.mic_active;
			if (heavy)
				app.heat_sec += dt;
			else {
				app.heat_sec -= dt * 2.0f;
				if (app.heat_sec < 0.0f)
					app.heat_sec = 0.0f;
			}
			int nl = (app.heat_sec >= (float)HEAT_WARN2_SEC) ? 2
			     : (app.heat_sec >= (float)HEAT_WARN1_SEC) ? 1 : 0;
			if (nl > prev_heat_level) {
				if (nl == 1)
					show_toast(&app, ui_t("Console esquentando — considere pausar em breve","Console warming up — consider pausing soon"));
				else
					show_toast(&app, ui_t("Console muito quente! Pause a música e deixe esfriar para não desligar o Xbox","Console very hot! Pause the music and let it cool down to avoid Xbox shutdown"));
			}
			prev_heat_level = nl;
			app.heat_level = nl;
		}
		if (snap.state == AUDIO_STATE_PLAYING) {
			app.vinyl_angle += dt * 1.15f;
			if (app.vinyl_angle > 6.2831853f)
				app.vinyl_angle -= 6.2831853f;
		}

		if (art_staging && snap.meta_generation != uploaded_meta_gen) {
				uint32_t gen = snap.meta_generation;
				if (audio_engine_copy_art(audio, art_staging, &gen)) {
					ui_gpu_upload_art(ui, art_staging);
				}
				uploaded_meta_gen = gen;
			}

			// Auto-load local .lrc / .txt lyrics whenever the playing track changes
			if (lyrics && snap.meta_generation != lyrics_loaded_gen) {
				lyrics_loaded_gen = snap.meta_generation;
				app.karaoke_manual_line = 0;
				if (snap.current_path[0] || snap.title[0]) {
					lyrics_load_for_track(lyrics, snap.current_path, snap.title, snap.artist, snap.album,
						app.modal_mode == UI_MODAL_KARAOKE);
				}
			}

		// Automatic background online cover download if the playing MP3 has no embedded/local cover
		if (cover_net && auto_tried && app.auto_online_cover &&
		    snap.state == AUDIO_STATE_PLAYING && !snap.has_art && !snap.is_live_stream &&
		    snap.current_path[0] && snap.meta_generation == uploaded_meta_gen &&
		    app.cover_net.state == COVER_NET_IDLE &&
		    !auto_cover_was_tried(auto_tried, snap.current_path)) {
			auto_cover_mark_tried(auto_tried, snap.current_path);
			cover_net_request_auto(cover_net, snap.current_path, snap.title, snap.artist, snap.album);
		}

		// Auto-advance to next track when current track finishes naturally
		if (snap.track_finished_seq != last_finished_seq) {
			last_finished_seq = snap.track_finished_seq;
			if (!snap.is_live_stream) {
				const char *next_path = browser_pick_next_path(
					&browser, snap.current_path, app.shuffle, app.repeat_mode, 0, &rng_state);
				if (next_path) {
					audio_engine_play(audio, next_path);
					sync_cursor_to_playing_path(&browser, next_path);
				}
			}
		}

		// Drain remote commands from the phone browser panel & DLNA controller
		if (web_cast) {
			WebCastCommand wcmd;
			while (web_cast_poll_command(web_cast, &wcmd)) {
				switch (wcmd.type) {
				case WCAST_CMD_PLAY_PAUSE:
					if (snap.state == AUDIO_STATE_PLAYING || snap.state == AUDIO_STATE_PAUSED) {
						audio_engine_toggle_pause(audio);
					} else {
						const BrowserEntry *sel = browser_selected(&browser);
						if (sel && sel->kind == ENTRY_TRACK) {
							char pbuf[BROWSER_MAX_PATH];
							snprintf(pbuf, sizeof(pbuf), "%s", sel->path);
							browser_capture_play_queue(&browser);
							audio_engine_play(audio, pbuf);
						}
					}
					break;
				case WCAST_CMD_PLAY:
					if (snap.state == AUDIO_STATE_PAUSED)
						audio_engine_set_paused(audio, false);
					break;
				case WCAST_CMD_PAUSE:
					if (snap.state == AUDIO_STATE_PLAYING)
						audio_engine_set_paused(audio, true);
					break;
				case WCAST_CMD_STOP:
					audio_engine_stop(audio);
					break;
				case WCAST_CMD_NEXT: {
					const char *np = browser_pick_next_path(
						&browser, snap.current_path, app.shuffle, app.repeat_mode, 1, &rng_state);
					if (np) {
						audio_engine_play(audio, np);
						sync_cursor_to_playing_path(&browser, np);
					}
					break;
				}
				case WCAST_CMD_PREV: {
					const char *pp = browser_pick_next_path(
						&browser, snap.current_path, app.shuffle, app.repeat_mode, -1, &rng_state);
					if (pp) {
						audio_engine_play(audio, pp);
						sync_cursor_to_playing_path(&browser, pp);
					}
					break;
				}
				case WCAST_CMD_SEEK_REL:
					audio_engine_seek_relative(audio, (double)wcmd.fval);
					break;
				case WCAST_CMD_SET_VOLUME: {
					float v = wcmd.fval;
					if (v < 0.0f) v = 0.0f;
					if (v > 1.0f) v = 1.0f;
					audio_engine_set_volume(audio, v);
					break;
				}
				case WCAST_CMD_SET_EQ: {
					int eq = wcmd.ival;
					if (eq < 0)
						audio_engine_cycle_eq(audio);
					else
						audio_engine_set_eq_preset(audio, eq % AUDIO_EQ_PRESET_COUNT);
					int shown = (eq < 0) ? ((snap.eq_preset + 1) % AUDIO_EQ_PRESET_COUNT) : (eq % AUDIO_EQ_PRESET_COUNT);
					char msg[80];
					snprintf(msg, sizeof(msg), ui_t("EQ (Celular): %s","EQ (Phone): %s"), ui_eq_name(shown));
					show_toast(&app, msg);
					break;
				}
				case WCAST_CMD_TOGGLE_SHUFFLE:
					app.shuffle = !app.shuffle;
					show_toast(&app, ui_t(app.shuffle ? "Aleatório (Celular): Ligado" : "Aleatório (Celular): Desligado", app.shuffle ? "Shuffle (Phone): On" : "Shuffle (Phone): Off"));
					break;
				case WCAST_CMD_CYCLE_REPEAT: {
					app.repeat_mode = (app.repeat_mode + 1) % 3;
					const char *m = (app.repeat_mode == 2) ? "Repetir: Faixa Atual"
					              : (app.repeat_mode == 1) ? "Repetir: Todas"
					                                       : "Repetir: Desligado";
					show_toast(&app, m);
					break;
				}
				case WCAST_CMD_CYCLE_LAYOUT: {
					app.layout_mode = (UiLayoutMode)((app.layout_mode + 1) % UI_LAYOUT_COUNT);
					char msg[80];
					snprintf(msg, sizeof(msg), ui_t("Layout (Celular): %s","Layout (Phone): %s"), ui_layout_mode_label(app.layout_mode));
					show_toast(&app, msg);
					break;
				}
				case WCAST_CMD_PLAY_PATH:
					if (wcmd.path[0]) {
						audio_engine_play(audio, wcmd.path);
						sync_cursor_to_playing_path(&browser, wcmd.path);
					}
					break;
				case WCAST_CMD_PLAY_PLAYLIST: {
					int pl_idx = wcmd.ival;
					int tr_idx = wcmd.ival2;
					if (pl_idx >= 0 && pl_idx < browser.playlists.count) {
						const Playlist *pl = &browser.playlists.lists[pl_idx];
						if (pl->track_count > 0) {
							if (tr_idx < 0 || tr_idx >= pl->track_count) tr_idx = 0;
							browser_set_view_mode(&browser, VIEW_PLAYLISTS);
							browser.active_playlist = pl_idx;
							browser.in_group = true;
							snprintf(browser.active_group, sizeof(browser.active_group), "%s", pl->name);
							browser_refresh_view(&browser);
								browser_set_cursor(&browser, tr_idx, UI_VISIBLE_ROWS);
								browser_capture_play_queue(&browser);
								audio_engine_play(audio, pl->tracks[tr_idx].path);
								char msg[96];
								snprintf(msg, sizeof(msg), "Playlist (Celular): %s", pl->name);
								show_toast(&app, msg);
						}
					}
					break;
				}
				case WCAST_CMD_RESCAN:
					refresh_active_library(&browser, ftp, web_cast, audio);
					break;
				case WCAST_CMD_RELOAD_COVER:
						audio_engine_reload_art(audio);
						if (app.modal_mode == UI_MODAL_COVER_PICKER)
							scan_cover_candidates(&app, &browser, &snap);
						break;
					case WCAST_CMD_SET_LANGUAGE:
						apply_language(&app, web_cast, wcmd.ival, true);
						show_toast(&app, ui_t("Idioma: Português","Language: English"));
						break;
					case WCAST_CMD_OPEN_KARAOKE:
						audio_engine_karaoke_set_enabled(audio, true);
						app.modal_mode = UI_MODAL_KARAOKE;
						app.karaoke_show_guide = false;
						show_toast(&app, "Modo Karaokê aberto pelo celular!");
						break;
					case WCAST_CMD_CLOSE_KARAOKE:
						if (app.modal_mode == UI_MODAL_KARAOKE)
							app.modal_mode = UI_MODAL_NONE;
						if (!snap.mic_active)
							audio_engine_karaoke_set_enabled(audio, false);
						break;
					default:
						break;
				}
			}
		}

		// Poll controller (pause input while Guide or Xbox keyboard is open)
		bool guide_open = xsdk_system_ui_open();
		INPUT_STATE pad;
		uint32_t pad_port = 0;
		if (!guide_open && !kb.active && read_any_controller(&pad, &pad_port)) {
			uint16_t btns = pad.gamepad.buttons;
			uint16_t pressed = (uint16_t)(btns & ~prev_buttons);
			bool lt_now = pad.gamepad.left_trigger > 120;
			bool rt_now = pad.gamepad.right_trigger > 120;
			bool lt_pressed = lt_now && !prev_lt;
			bool rt_pressed = rt_now && !prev_rt;
			bool ls_left_now = pad.gamepad.thumb_lx < -18000;
			bool ls_right_now = pad.gamepad.thumb_lx > 18000;
			bool ls_left_pressed = ls_left_now && !prev_ls_left;
			bool ls_right_pressed = ls_right_now && !prev_ls_right;

			// v1.6.6: BACK+START toggles PT/EN (checked before modal branches so
			// it works everywhere; the frame is consumed, no other action fires).
			if ((btns & INPUT_GAMEPAD_BACK) && (pressed & INPUT_GAMEPAD_START)) {
				apply_language(&app, web_cast, app.lang == 1 ? 0 : 1, true);
				show_toast(&app, ui_t("Idioma: Português (BACK+START troca)","Language: English (BACK+START switches)"));
				prev_buttons = btns;
				prev_lt = lt_now;
				prev_rt = rt_now;
				prev_ls_left = ls_left_now;
				prev_ls_right = ls_right_now;
				ui_gpu_render_frame(ui, &browser, &snap, &app);
				frame_no++;
				continue;
			}

			if (app.modal_mode != UI_MODAL_NONE) {
				// ------------------------------------------------------
				// Floating Modal Input Handling
				// ------------------------------------------------------
				if (app.modal_mode == UI_MODAL_ADD_PLAYLIST) {
						int m_total = browser.playlists.count + 1;

						// Switch selection scope (Single / Selecionar todos / Pasta inteira) with X, LB/RB, or D-Pad Left/Right
						if (pending.scope_count > 1) {
							int sdir = 0;
							if (pressed & (INPUT_GAMEPAD_DPAD_LEFT | INPUT_GAMEPAD_LEFT_SHOULDER))
								sdir = -1;
							else if (pressed & (INPUT_GAMEPAD_DPAD_RIGHT | INPUT_GAMEPAD_RIGHT_SHOULDER | INPUT_GAMEPAD_X))
								sdir = 1;
							if (sdir != 0) {
								pending.scope_idx = (pending.scope_idx + sdir + pending.scope_count) % pending.scope_count;
								refresh_playlist_modal_labels(&browser, &app, &pending);
							}
						}

						int dir = 0;
					if ((btns & INPUT_GAMEPAD_DPAD_UP) || pad.gamepad.thumb_ly > 14000)
						dir = -1;
					else if ((btns & INPUT_GAMEPAD_DPAD_DOWN) || pad.gamepad.thumb_ly < -14000)
						dir = 1;

					if (dir != 0) {
						if (dir != nav_dir_held) {
							app.modal_cursor = (app.modal_cursor + dir + m_total) % m_total;
							nav_dir_held = dir;
							nav_repeat_timer = 0.25f;
						} else {
							nav_repeat_timer -= dt;
							if (nav_repeat_timer <= 0.0f) {
								app.modal_cursor = (app.modal_cursor + dir + m_total) % m_total;
								nav_repeat_timer = 0.09f;
							}
						}
					} else {
						nav_dir_held = 0;
					}

					if (app.modal_cursor < app.modal_scroll)
						app.modal_scroll = app.modal_cursor;
					if (app.modal_cursor >= app.modal_scroll + UI_MODAL_VISIBLE_ROWS)
						app.modal_scroll = app.modal_cursor - UI_MODAL_VISIBLE_ROWS + 1;
					if (app.modal_scroll < 0)
						app.modal_scroll = 0;

					if (pressed & INPUT_GAMEPAD_A) {
							app.modal_mode = UI_MODAL_NONE;
							if (app.modal_cursor == 0) {
								start_new_playlist_prompt(&kb, &browser, &app, &pending, true, pad_port);
							} else {
								int pl_idx = app.modal_cursor - 1;
								if (apply_pending_to_playlist(&browser, &app, &pending, pl_idx, -1))
									pending.active = false;
							}
						} else if (pressed & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_Y)) {
							app.modal_mode = UI_MODAL_NONE;
							pending.active = false;
						}
					} else if (app.modal_mode == UI_MODAL_CONFIRM_DUPLICATE) {
						if (pressed & INPUT_GAMEPAD_A) {
							// Só tocar 1 vez (skip duplicates, still add new tracks)
							app.modal_mode = UI_MODAL_NONE;
							(void)apply_pending_to_playlist(&browser, &app, &pending, pending.target_pl_idx, 0);
							pending.active = false;
						} else if (pressed & INPUT_GAMEPAD_X) {
							// Manter repetida (allow duplicates)
							app.modal_mode = UI_MODAL_NONE;
							(void)apply_pending_to_playlist(&browser, &app, &pending, pending.target_pl_idx, 1);
							pending.active = false;
						} else if (pressed & INPUT_GAMEPAD_B) {
							app.modal_mode = UI_MODAL_NONE;
							pending.active = false;
						}
					} else if (app.modal_mode == UI_MODAL_CONFIRM_DELETE) {
					if (pressed & INPUT_GAMEPAD_A) {
						int del_idx = app.modal_delete_pl_idx;
						char del_name[PLAYLIST_MAX_NAME];
						del_name[0] = '\0';
						if (del_idx >= 0 && del_idx < browser.playlists.count)
							snprintf(del_name, sizeof(del_name), "%s", browser.playlists.lists[del_idx].name);
						if (playlists_delete(&browser.playlists, del_idx)) {
							char msg[112];
							snprintf(msg, sizeof(msg), "Playlist excluída: %s", del_name);
							show_toast(&app, msg);
							browser_refresh_view(&browser);
						} else {
							show_toast(&app, "Erro ao excluir playlist");
						}
						app.modal_mode = UI_MODAL_NONE;
					} else if (pressed & INPUT_GAMEPAD_B) {
						app.modal_mode = UI_MODAL_NONE;
					}
					} else if (app.modal_mode == UI_MODAL_FTP_GUIDE) {
						if (lt_pressed) {
							sync_web_cast_drives(web_cast, &browser);
							app.modal_mode = UI_MODAL_PHONE_QR;
						} else if (pressed & INPUT_GAMEPAD_A) {
							if (ftp) {
							if (ftp_server_is_running(ftp)) {
								ftp_server_stop(ftp);
								show_toast(&app, "Servidor FTP desligado");
							} else {
								ensure_capas_folder(&browser);
								sync_ftp_drives(ftp, &browser);
								if (ftp_server_start(ftp, 21)) {
									show_toast(&app, "Servidor FTP ligado! Conecte pelo celular");
								} else {
									show_toast(&app, "Não foi possível abrir o FTP");
								}
							}
						}
					} else if (pressed & INPUT_GAMEPAD_Y) {
						open_online_cover_modal(&app, &browser, &snap, cover_net);
						} else if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
							ensure_capas_folder(&browser);
							app.modal_cursor = 0;
							app.modal_scroll = 0;
							scan_cover_candidates(&app, &browser, &snap);
							app.modal_mode = UI_MODAL_COVER_PICKER;
						} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
							app.layout_mode = (UiLayoutMode)((app.layout_mode + 1) % UI_LAYOUT_COUNT);
							char msg[80];
							snprintf(msg, sizeof(msg), "Layout (%d/%d): %s",
								(int)app.layout_mode + 1, UI_LAYOUT_COUNT, ui_layout_mode_label(app.layout_mode));
							show_toast(&app, msg);
							} else if (pressed & INPUT_GAMEPAD_X) {
								refresh_active_library(&browser, ftp, web_cast, audio);
								show_toast(&app, "Biblioteca e capas atualizadas!");
						} else if (pressed & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_BACK)) {
							app.modal_mode = UI_MODAL_NONE;
						} else if (pressed & INPUT_GAMEPAD_START) {
							running = false;
						}
					} else if (app.modal_mode == UI_MODAL_PHONE_QR) {
						if (pressed & INPUT_GAMEPAD_A) {
							if (web_cast) {
								if (web_cast_is_running(web_cast)) {
									web_cast_stop(web_cast);
									show_toast(&app, "Servidor Wi-Fi e DLNA desligados");
								} else {
									ensure_capas_folder(&browser);
									sync_web_cast_drives(web_cast, &browser);
									web_cast_update_playlists(web_cast, &browser.playlists);
									if (web_cast_start(web_cast, 8080)) {
										show_toast(&app, "Wi-Fi & DLNA ligados! Escaneie o QR Code");
									} else {
										show_toast(&app, "Não foi possível iniciar o servidor Wi-Fi");
									}
								}
							}
							} else if (rt_pressed) {
								ensure_capas_folder(&browser);
								sync_ftp_drives(ftp, &browser);
								app.modal_mode = UI_MODAL_FTP_GUIDE;
							} else if (lt_pressed) {
								audio_engine_karaoke_set_enabled(audio, true);
								app.modal_mode = UI_MODAL_KARAOKE;
								app.karaoke_show_guide = false;
								show_toast(&app, "Modo Karaokê ligado! Aperte RT para ver o guia do Chrome");
							} else if (pressed & INPUT_GAMEPAD_Y) {
							open_online_cover_modal(&app, &browser, &snap, cover_net);
						} else if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
							ensure_capas_folder(&browser);
							app.modal_cursor = 0;
							app.modal_scroll = 0;
							scan_cover_candidates(&app, &browser, &snap);
							app.modal_mode = UI_MODAL_COVER_PICKER;
						} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
							app.layout_mode = (UiLayoutMode)((app.layout_mode + 1) % UI_LAYOUT_COUNT);
							char msg[80];
							snprintf(msg, sizeof(msg), "Layout (%d/%d): %s",
								(int)app.layout_mode + 1, UI_LAYOUT_COUNT, ui_layout_mode_label(app.layout_mode));
							show_toast(&app, msg);
						} else if (pressed & INPUT_GAMEPAD_X) {
							refresh_active_library(&browser, ftp, web_cast, audio);
							show_toast(&app, "Biblioteca, playlists e capas atualizadas!");
						} else if (pressed & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_BACK)) {
							app.modal_mode = UI_MODAL_NONE;
						} else if (pressed & INPUT_GAMEPAD_START) {
								running = false;
							}
							} else if (app.modal_mode == UI_MODAL_KARAOKE) {
								if ((btns & INPUT_GAMEPAD_LEFT_SHOULDER) && (btns & INPUT_GAMEPAD_RIGHT_SHOULDER) &&
								    (pressed & (INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER))) {
									// LB+RB chord (v1.6.4): toggle mic accompaniment (visual pulse + ducking).
									// Checked first so the single-shoulder actions below stay untouched.
									bool na = !snap.karaoke_accomp;
									audio_engine_karaoke_set_accomp(audio, na);
									audio_engine_karaoke_set_duck(audio, na);
									show_toast(&app, na ? "Acompanhamento do microfone: LIGADO (pulso + música baixa ao cantar)"
									                        : "Acompanhamento do microfone: DESLIGADO");
								} else if (pressed & INPUT_GAMEPAD_A) {
									if (snap.state == AUDIO_STATE_PLAYING || snap.state == AUDIO_STATE_PAUSED) {
										audio_engine_toggle_pause(audio);
										show_toast(&app, snap.state == AUDIO_STATE_PLAYING ? "Música pausada (microfone continua ativo)" : "Reproduzindo");
									} else {
									const BrowserEntry *sel = browser_selected(&browser);
									if (sel && sel->kind == ENTRY_TRACK) {
										char play_path[BROWSER_MAX_PATH];
										snprintf(play_path, sizeof(play_path), "%s", sel->path);
										browser_capture_play_queue(&browser);
										audio_engine_play(audio, play_path);
									}
								}
								} else if (pressed & INPUT_GAMEPAD_X) {
									int next_vc = (snap.karaoke_vocal_cut + 1) % 3;
									audio_engine_karaoke_set_vocal_cut(audio, next_vc);
									char msg[80];
									snprintf(msg, sizeof(msg), "Redução de Voz Original: %s", audio_karaoke_vocal_cut_label(next_vc));
									show_toast(&app, msg);
								} else if ((btns & INPUT_GAMEPAD_LEFT_SHOULDER) &&
								           (pressed & (INPUT_GAMEPAD_DPAD_LEFT | INPUT_GAMEPAD_DPAD_RIGHT))) {
									// LB+DPad sync chord (v1.6.4): checked BEFORE the single-LB echo
									// branch below (single LB alone still cycles echo). LB is held,
									// so a plain LB press (echo) never fires here.
									int step = (pressed & INPUT_GAMEPAD_DPAD_RIGHT) ? 100 : -100;
									int nv = snap.karaoke_music_shift_ms + step;
									if (nv > 2000) nv = 2000;
									if (nv < -2000) nv = -2000;
									audio_engine_karaoke_set_music_shift(audio, nv);
									char msg[96];
									snprintf(msg, sizeof(msg), "Sincronia da música: %+d ms (%s)",
										nv, nv > 0 ? "música atrasada" : nv < 0 ? "música adiantada" : "sem atraso");
									show_toast(&app, msg);
								} else if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
									int next_ec = (snap.karaoke_echo_level + 1) % 4;
									audio_engine_karaoke_set_echo(audio, next_ec);
									char msg[80];
									snprintf(msg, sizeof(msg), "Eco / Reverb no Microfone: %s", audio_karaoke_echo_label(next_ec));
									show_toast(&app, msg);
								} else if (pressed & INPUT_GAMEPAD_Y) {
								if (lyrics) {
									if (snap.title[0] || snap.current_path[0]) {
										lyrics_request_online_search(lyrics,
											snap.current_path, snap.title, snap.artist, NULL);
										show_toast(&app, "Buscando letra sincronizada online…");
									} else {
										show_toast(&app, "Toque uma música ou aperte START para digitar a busca");
									}
								}
							} else if (pressed & INPUT_GAMEPAD_START) {
								char init_q[128] = {0};
								if (snap.artist[0] && snap.title[0])
									snprintf(init_q, sizeof(init_q), "%s %s", snap.artist, snap.title);
								else if (snap.title[0])
									snprintf(init_q, sizeof(init_q), "%s", snap.title);
								start_lyrics_search_prompt(&kb, lyrics, &app, &snap, init_q, pad_port);
							} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
								const char *next_path = browser_pick_next_path(
									&browser, snap.current_path, app.shuffle, app.repeat_mode, 1, &rng_state);
								if (next_path) {
									audio_engine_play(audio, next_path);
									sync_cursor_to_playing_path(&browser, next_path);
								}
							} else if (rt_pressed) {
								app.karaoke_show_guide = !app.karaoke_show_guide;
							} else if (lt_pressed) {
								sync_web_cast_drives(web_cast, &browser);
								app.modal_mode = UI_MODAL_PHONE_QR;
							} else if (pressed & INPUT_GAMEPAD_DPAD_UP) {
								float nv = snap.karaoke_mic_vol + 0.10f;
								if (nv > 1.8f) nv = 1.8f;
								audio_engine_karaoke_set_mic_vol(audio, nv);
								char msg[64];
								snprintf(msg, sizeof(msg), "Volume da Voz (Mic): %d%%", (int)(nv * 100.0f + 0.5f));
								show_toast(&app, msg);
							} else if (pressed & INPUT_GAMEPAD_DPAD_DOWN) {
								float nv = snap.karaoke_mic_vol - 0.10f;
								if (nv < 0.0f) nv = 0.0f;
								audio_engine_karaoke_set_mic_vol(audio, nv);
								char msg[64];
								snprintf(msg, sizeof(msg), "Volume da Voz (Mic): %d%%", (int)(nv * 100.0f + 0.5f));
								show_toast(&app, msg);
							} else if (pressed & INPUT_GAMEPAD_DPAD_RIGHT) {
								float nv = snap.karaoke_music_vol + 0.10f;
								if (nv > 1.0f) nv = 1.0f;
								audio_engine_karaoke_set_music_vol(audio, nv);
								char msg[64];
								snprintf(msg, sizeof(msg), "Volume da Música: %d%%", (int)(nv * 100.0f + 0.5f));
								show_toast(&app, msg);
							} else if (pressed & INPUT_GAMEPAD_DPAD_LEFT) {
								float nv = snap.karaoke_music_vol - 0.10f;
								if (nv < 0.0f) nv = 0.0f;
								audio_engine_karaoke_set_music_vol(audio, nv);
								char msg[64];
								snprintf(msg, sizeof(msg), "Volume da Música: %d%%", (int)(nv * 100.0f + 0.5f));
								show_toast(&app, msg);
							} else if (pressed & (INPUT_GAMEPAD_B | INPUT_GAMEPAD_BACK)) {
								app.modal_mode = UI_MODAL_NONE;
								if (!snap.mic_active)
									audio_engine_karaoke_set_enabled(audio, false);
							}

							// Right Stick Y: scroll unsynced .txt lyrics OR adjust master volume
							if (!app.karaoke_show_guide && !app.lyrics.synced && app.lyrics.line_count > 0) {
								int sdir = 0;
								if (pad.gamepad.thumb_ry > 15000) sdir = -1;
								else if (pad.gamepad.thumb_ry < -15000) sdir = 1;
								if (sdir != 0) {
									if (sdir != nav_dir_held) {
										app.karaoke_manual_line += sdir;
										nav_dir_held = sdir;
										nav_repeat_timer = 0.22f;
									} else {
										nav_repeat_timer -= dt;
										if (nav_repeat_timer <= 0.0f) {
											app.karaoke_manual_line += sdir;
											nav_repeat_timer = 0.10f;
										}
									}
									if (app.karaoke_manual_line < 0) app.karaoke_manual_line = 0;
									if (app.karaoke_manual_line >= app.lyrics.line_count)
										app.karaoke_manual_line = app.lyrics.line_count - 1;
								} else {
									nav_dir_held = 0;
								}
							} else if (pad.gamepad.thumb_ry > 14000 || pad.gamepad.thumb_ry < -14000) {
								float norm = (float)pad.gamepad.thumb_ry / 32767.0f;
								audio_engine_adjust_volume(audio, norm * 0.015f);
							}
						} else if (app.modal_mode == UI_MODAL_COVER_PICKER) {
					if (app.cover_count > 0) {
						int dir = 0;
						if ((btns & INPUT_GAMEPAD_DPAD_UP) || pad.gamepad.thumb_ly > 14000)
							dir = -1;
						else if ((btns & INPUT_GAMEPAD_DPAD_DOWN) || pad.gamepad.thumb_ly < -14000)
							dir = 1;

						if (dir != 0) {
							if (dir != nav_dir_held) {
								app.modal_cursor = (app.modal_cursor + dir + app.cover_count) % app.cover_count;
								nav_dir_held = dir;
								nav_repeat_timer = 0.24f;
							} else {
								nav_repeat_timer -= dt;
								if (nav_repeat_timer <= 0.0f) {
									app.modal_cursor = (app.modal_cursor + dir + app.cover_count) % app.cover_count;
									nav_repeat_timer = 0.08f;
								}
							}
						} else {
							nav_dir_held = 0;
						}

						if (app.modal_cursor < app.modal_scroll)
							app.modal_scroll = app.modal_cursor;
						if (app.modal_cursor >= app.modal_scroll + UI_COVER_VISIBLE_ROWS)
							app.modal_scroll = app.modal_cursor - UI_COVER_VISIBLE_ROWS + 1;
						if (app.modal_scroll < 0)
							app.modal_scroll = 0;
					}

					if ((pressed & INPUT_GAMEPAD_A) || (pressed & INPUT_GAMEPAD_X)) {
						bool whole_folder = ((pressed & INPUT_GAMEPAD_X) != 0);
						if (app.cover_count == 0) {
							show_toast(&app, "Envie imagens JPG/PNG para /USB1/Capas/ via FTP");
						} else if (!app.cover_target_path[0]) {
							show_toast(&app, "Toque ou selecione uma música antes de escolher a capa");
						} else if (app.modal_cursor >= 0 && app.modal_cursor < app.cover_count) {
							const UiCoverCandidate *cv = &app.covers[app.modal_cursor];
							char out_dst[512];
							if (metadata_assign_cover_file(cv->full_path, app.cover_target_path, whole_folder, out_dst, sizeof(out_dst))) {
								audio_engine_reload_art(audio);
								show_toast(&app, whole_folder ? "Capa aplicada à pasta toda!" : "Capa aplicada à música!");
								app.modal_mode = UI_MODAL_NONE;
							} else {
								show_toast(&app, "Erro ao salvar capa no USB");
							}
						}
					} else if (pressed & INPUT_GAMEPAD_Y) {
						scan_cover_candidates(&app, &browser, &snap);
						show_toast(&app, "Lista de imagens recarregada");
					} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
						open_online_cover_modal(&app, &browser, &snap, cover_net);
					} else if (pressed & INPUT_GAMEPAD_B) {
						app.modal_mode = UI_MODAL_FTP_GUIDE;
					} else if (pressed & INPUT_GAMEPAD_BACK) {
						app.modal_mode = UI_MODAL_NONE;
					}
				} else if (app.modal_mode == UI_MODAL_ONLINE_COVER) {
					int rc_cnt = app.cover_net.result_count;
					if (rc_cnt > 0) {
						int dir = 0;
						if ((btns & INPUT_GAMEPAD_DPAD_UP) || pad.gamepad.thumb_ly > 14000)
							dir = -1;
						else if ((btns & INPUT_GAMEPAD_DPAD_DOWN) || pad.gamepad.thumb_ly < -14000)
							dir = 1;

						if (dir != 0) {
							if (dir != nav_dir_held) {
								app.modal_cursor = (app.modal_cursor + dir + rc_cnt) % rc_cnt;
								nav_dir_held = dir;
								nav_repeat_timer = 0.24f;
							} else {
								nav_repeat_timer -= dt;
								if (nav_repeat_timer <= 0.0f) {
									app.modal_cursor = (app.modal_cursor + dir + rc_cnt) % rc_cnt;
									nav_repeat_timer = 0.08f;
								}
							}
						} else {
							nav_dir_held = 0;
						}

						if (app.modal_cursor >= rc_cnt)
							app.modal_cursor = rc_cnt - 1;
						if (app.modal_cursor < 0)
							app.modal_cursor = 0;
						if (app.modal_cursor < app.modal_scroll)
							app.modal_scroll = app.modal_cursor;
						if (app.modal_cursor >= app.modal_scroll + UI_COVER_VISIBLE_ROWS)
							app.modal_scroll = app.modal_cursor - UI_COVER_VISIBLE_ROWS + 1;
						if (app.modal_scroll < 0)
							app.modal_scroll = 0;
					}

					if ((pressed & INPUT_GAMEPAD_A) || (pressed & INPUT_GAMEPAD_X)) {
						bool whole_folder = ((pressed & INPUT_GAMEPAD_X) != 0);
						if (!cover_net) {
							show_toast(&app, "Serviço de capas online indisponível");
						} else if (app.cover_net.state == COVER_NET_SEARCHING || app.cover_net.state == COVER_NET_DOWNLOADING) {
							show_toast(&app, "Aguarde a operação atual terminar…");
						} else if (!app.cover_target_path[0]) {
							show_toast(&app, "Toque ou selecione uma música antes de baixar a capa");
						} else if (rc_cnt == 0) {
							show_toast(&app, "Aperte Y para digitar outro nome de música ou artista");
						} else if (app.modal_cursor >= 0 && app.modal_cursor < rc_cnt) {
							ensure_capas_folder(&browser);
							cover_net_request_download(cover_net, &app.cover_net.results[app.modal_cursor],
								app.cover_target_path, whole_folder);
						}
					} else if (pressed & INPUT_GAMEPAD_Y) {
						start_cover_search_prompt(&kb, cover_net, &app, app.cover_net.query, pad_port);
					} else if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
						app.auto_online_cover = !app.auto_online_cover;
						show_toast(&app, app.auto_online_cover
							? "Auto-Capas da Internet: LIGADO"
							: "Auto-Capas da Internet: DESLIGADO");
					} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
						ensure_capas_folder(&browser);
						app.modal_cursor = 0;
						app.modal_scroll = 0;
						scan_cover_candidates(&app, &browser, &snap);
						app.modal_mode = UI_MODAL_COVER_PICKER;
					} else if (pressed & INPUT_GAMEPAD_B) {
						app.modal_mode = UI_MODAL_FTP_GUIDE;
					} else if (pressed & INPUT_GAMEPAD_BACK) {
						app.modal_mode = UI_MODAL_NONE;
					}
				}
			} else {
				// ------------------------------------------------------
				// Main Browser & Player Controls
				// ------------------------------------------------------
					if (pressed & INPUT_GAMEPAD_BACK) {
						ensure_capas_folder(&browser);
						sync_ftp_drives(ftp, &browser);
						sync_web_cast_drives(web_cast, &browser);
						web_cast_update_playlists(web_cast, &browser.playlists);
						app.modal_mode = UI_MODAL_PHONE_QR;
					}

				// Up / Down navigation (D-Pad or Left Stick Y) with fast auto-repeat
				int dir = 0;
				if ((btns & INPUT_GAMEPAD_DPAD_UP) || pad.gamepad.thumb_ly > 14000)
					dir = -1;
				else if ((btns & INPUT_GAMEPAD_DPAD_DOWN) || pad.gamepad.thumb_ly < -14000)
					dir = 1;

				if (dir != 0) {
					if (dir != nav_dir_held) {
						browser_move_cursor(&browser, dir, UI_VISIBLE_ROWS);
						nav_dir_held = dir;
						nav_repeat_timer = 0.28f;
					} else {
						nav_repeat_timer -= dt;
						if (nav_repeat_timer <= 0.0f) {
							browser_move_cursor(&browser, dir, UI_VISIBLE_ROWS);
							nav_repeat_timer = 0.055f;
						}
					}
				} else {
					nav_dir_held = 0;
					nav_repeat_timer = 0.0f;
				}

				// D-Pad Left / Right: Switch between the 5 tabs
				if (pressed & INPUT_GAMEPAD_DPAD_LEFT) {
					int next_m = ((int)browser.view_mode - 1 + VIEW_MODE_COUNT) % VIEW_MODE_COUNT;
					browser_set_view_mode(&browser, (BrowserViewMode)next_m);
				}
				if (pressed & INPUT_GAMEPAD_DPAD_RIGHT) {
					int next_m = ((int)browser.view_mode + 1) % VIEW_MODE_COUNT;
					browser_set_view_mode(&browser, (BrowserViewMode)next_m);
				}

				// Left Stick Left / Right: Fast page jump (-8 / +8 rows)
				if (ls_left_pressed) {
					browser_move_cursor(&browser, -8, UI_VISIBLE_ROWS);
				}
				if (ls_right_pressed) {
					browser_move_cursor(&browser, 8, UI_VISIBLE_ROWS);
				}

				// A: Enter folder/artist/genre/playlist, create new playlist, or play track
				if (pressed & INPUT_GAMEPAD_A) {
						const BrowserEntry *sel = browser_selected(&browser);
						if (sel) {
							if (sel->kind == ENTRY_NEW_PLAYLIST) {
								pending.active = false;
								start_new_playlist_prompt(&kb, &browser, &app, &pending, false, pad_port);
							} else if (sel->kind == ENTRY_TRACK) {
								char play_path[BROWSER_MAX_PATH];
								snprintf(play_path, sizeof(play_path), "%s", sel->path);
								browser_capture_play_queue(&browser);
								audio_engine_play(audio, play_path);
								rng_state ^= (uint32_t)(app.time_sec * 1000.0f) + 1u;
							} else {
								browser_enter_selected(&browser);
						}
					}
				}

				// B: Go up parent folder / exit Artist, Genre or Playlist drill-down
				if (pressed & INPUT_GAMEPAD_B) {
					browser_go_up(&browser);
				}

				// X: Play / Pause toggle
				if (pressed & INPUT_GAMEPAD_X) {
						if (snap.state == AUDIO_STATE_PLAYING || snap.state == AUDIO_STATE_PAUSED) {
							audio_engine_toggle_pause(audio);
							show_toast(&app, snap.state == AUDIO_STATE_PLAYING ? "Pausado" : "Reproduzindo");
						} else {
							const BrowserEntry *sel = browser_selected(&browser);
							if (sel && sel->kind == ENTRY_TRACK) {
								char play_path[BROWSER_MAX_PATH];
								snprintf(play_path, sizeof(play_path), "%s", sel->path);
								browser_capture_play_queue(&browser);
								audio_engine_play(audio, play_path);
							}
						}
					}

				// Y: Context-sensitive Playlist action
				if (pressed & INPUT_GAMEPAD_Y) {
						if (browser.drive_count == 0) {
							browser_detect_drives(&browser);
							sync_ftp_drives(ftp, &browser);
							sync_web_cast_drives(web_cast, &browser);
							show_toast(&app, browser.drive_count > 0 ? "Unidade USB detectada!" : "Nenhum USB conectado");
					} else {
						const BrowserEntry *sel = browser_selected(&browser);
						if (browser.view_mode == VIEW_PLAYLISTS && browser.in_group) {
							if (sel && sel->kind == ENTRY_TRACK && browser.active_playlist >= 0) {
								if (playlists_remove_track(&browser.playlists, browser.active_playlist, browser.cursor)) {
									browser_refresh_view(&browser);
									show_toast(&app, "Música removida da playlist");
								}
							}
						} else if (browser.view_mode == VIEW_PLAYLISTS && !browser.in_group) {
							if (sel && sel->kind == ENTRY_PLAYLIST) {
								app.modal_mode = UI_MODAL_CONFIRM_DELETE;
								app.modal_delete_pl_idx = sel->playlist_idx;
								snprintf(app.modal_target_label, sizeof(app.modal_target_label),
									"%s (%d faixas)", sel->name, sel->item_count);
							} else {
								pending.active = false;
								start_new_playlist_prompt(&kb, &browser, &app, &pending, false, pad_port);
							}
						} else if (sel && (sel->kind == ENTRY_TRACK || sel->kind == ENTRY_DIR ||
						                   sel->kind == ENTRY_ARTIST || sel->kind == ENTRY_GENRE)) {
								memset(&pending, 0, sizeof(pending));
								pending.active = true;
								pending.kind = sel->kind;
								snprintf(pending.path, sizeof(pending.path), "%s", sel->path);
								snprintf(pending.name, sizeof(pending.name), "%s", sel->name);
								snprintf(pending.current_dir, sizeof(pending.current_dir), "%s", browser.current_dir);

								int total_items = 0;
								const BrowserEntry *all_items = browser_items(&browser, &total_items);
								int track_cnt = 0;
								for (int i = 0; i < total_items; i++) {
									if (all_items[i].kind == ENTRY_TRACK)
										track_cnt++;
								}
								pending.view_track_count = track_cnt;

								if (sel->kind == ENTRY_TRACK) {
									pending.scopes[pending.scope_count++] = PL_SCOPE_SINGLE_TRACK;
									if (track_cnt > 1)
										pending.scopes[pending.scope_count++] = PL_SCOPE_VIEW_ALL;
									if (browser.view_mode == VIEW_FOLDERS && browser.current_dir[0])
										pending.scopes[pending.scope_count++] = PL_SCOPE_CURRENT_FOLDER;
								} else if (sel->kind == ENTRY_DIR) {
									pending.scopes[pending.scope_count++] = PL_SCOPE_SELECTED_FOLDER;
									if (browser.current_dir[0])
										pending.scopes[pending.scope_count++] = PL_SCOPE_CURRENT_FOLDER;
								} else {
									pending.scopes[pending.scope_count++] = PL_SCOPE_GROUP;
									if (browser.scanner.count > 0)
										pending.scopes[pending.scope_count++] = PL_SCOPE_LIBRARY_ALL;
								}
								pending.scope_idx = 0;
								refresh_playlist_modal_labels(&browser, &app, &pending);

								app.modal_mode = UI_MODAL_ADD_PLAYLIST;
								app.modal_cursor = browser.playlists.count > 0 ? 1 : 0;
								app.modal_scroll = 0;
							} else {
								show_toast(&app, "Selecione uma música, pasta, artista ou ritmo");
							}
					}
				}

					// LB + RB together: Quick-switch visual layout (6 layouts na v1.6.4)
					bool both_shoulders = ((btns & INPUT_GAMEPAD_LEFT_SHOULDER) && (btns & INPUT_GAMEPAD_RIGHT_SHOULDER));
					if (both_shoulders && (pressed & (INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER))) {
						app.layout_mode = (UiLayoutMode)((app.layout_mode + 1) % UI_LAYOUT_COUNT);
						char msg[80];
						snprintf(msg, sizeof(msg), "Layout (%d/%d): %s",
							(int)app.layout_mode + 1, UI_LAYOUT_COUNT, ui_layout_mode_label(app.layout_mode));
						show_toast(&app, msg);
						} else if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
							if (browser.drive_count > 0) {
								int next_d = (browser.active_drive - 1 + browser.drive_count) % browser.drive_count;
								browser_select_drive(&browser, next_d);
								sync_ftp_drives(ftp, &browser);
								sync_web_cast_drives(web_cast, &browser);
								char msg[64];
								snprintf(msg, sizeof(msg), "Unidade: %s", browser.drives[next_d].label);
								show_toast(&app, msg);
							} else {
								browser_detect_drives(&browser);
								sync_ftp_drives(ftp, &browser);
								sync_web_cast_drives(web_cast, &browser);
							}
						} else if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) {
							if (browser.drive_count > 0) {
								int next_d = (browser.active_drive + 1) % browser.drive_count;
								browser_select_drive(&browser, next_d);
								sync_ftp_drives(ftp, &browser);
								sync_web_cast_drives(web_cast, &browser);
								char msg[64];
								snprintf(msg, sizeof(msg), "Unidade: %s", browser.drives[next_d].label);
								show_toast(&app, msg);
							} else {
								browser_detect_drives(&browser);
								sync_ftp_drives(ftp, &browser);
								sync_web_cast_drives(web_cast, &browser);
							}
						}

				// LT / RT: Previous / Next Track
				if (lt_pressed) {
					if (snap.position_sec > 4.0) {
						audio_engine_seek_relative(audio, -snap.position_sec);
						show_toast(&app, "Reiniciando faixa");
					} else {
						const char *prev_path = browser_pick_next_path(
							&browser, snap.current_path, app.shuffle, app.repeat_mode, -1, &rng_state);
						if (prev_path) {
							audio_engine_play(audio, prev_path);
							sync_cursor_to_playing_path(&browser, prev_path);
						}
					}
				}
				if (rt_pressed) {
					const char *next_path = browser_pick_next_path(
						&browser, snap.current_path, app.shuffle, app.repeat_mode, 1, &rng_state);
					if (next_path) {
						audio_engine_play(audio, next_path);
						sync_cursor_to_playing_path(&browser, next_path);
					}
				}

				// START: Cycle 3-Band Equalizer Preset
					if (pressed & INPUT_GAMEPAD_START) {
						audio_engine_cycle_eq(audio);
						int next_eq = (snap.eq_preset + 1) % AUDIO_EQ_PRESET_COUNT;
						const EqPreset *eqp = audio_eq_preset_info(next_eq);
						char msg[96];
						snprintf(msg, sizeof(msg), ui_t("EQ (%d/%d): %s  [G %+.1f · M %+.1f · A %+.1f dB]","EQ (%d/%d): %s  [L %+.1f · M %+.1f · H %+.1f dB]"),
							next_eq + 1, AUDIO_EQ_PRESET_COUNT, ui_eq_name(next_eq),
							(double)eqp->low_db, (double)eqp->mid_db, (double)eqp->high_db);
						show_toast(&app, msg);
					}

				// L3: Shuffle toggle
				if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
					app.shuffle = !app.shuffle;
					show_toast(&app, app.shuffle ? "Modo Aleatório: Ligado" : "Modo Aleatório: Desligado");
				}

				// R3: Repeat cycle
				if (pressed & INPUT_GAMEPAD_RIGHT_THUMB) {
					app.repeat_mode = (app.repeat_mode + 1) % 3;
					const char *m = (app.repeat_mode == 2) ? "Repetir: Faixa Atual"
					              : (app.repeat_mode == 1) ? "Repetir: Todas as Faixas"
					                                       : "Repetir: Desligado";
					show_toast(&app, m);
				}

				// Right Stick Y: Smooth Volume Up / Down
				if (pad.gamepad.thumb_ry > 12000 || pad.gamepad.thumb_ry < -12000) {
					float norm = (float)pad.gamepad.thumb_ry / 32767.0f;
					audio_engine_adjust_volume(audio, norm * 0.015f);
					if (vol_toast_cooldown <= 0.0f) {
						float v = snap.volume + norm * 0.015f;
						if (v < 0.0f) v = 0.0f;
						if (v > 1.0f) v = 1.0f;
						char msg[48];
						snprintf(msg, sizeof(msg), "Volume: %d%%", (int)(v * 100.0f + 0.5f));
						show_toast(&app, msg);
						vol_toast_cooldown = 0.18f;
					}
				}

				// Right Stick X: Seek -10s / +10s
				if (seek_cooldown <= 0.0f && (pad.gamepad.thumb_rx > 18000 || pad.gamepad.thumb_rx < -18000)) {
					double delta = (pad.gamepad.thumb_rx > 0) ? 10.0 : -10.0;
					audio_engine_seek_relative(audio, delta);
					show_toast(&app, delta > 0 ? "Avançar +10s" : "Voltar -10s");
					seek_cooldown = 0.35f;
				}
			}

			prev_buttons = btns;
			prev_lt = lt_now;
			prev_rt = rt_now;
			prev_ls_left = ls_left_now;
			prev_ls_right = ls_right_now;
		} else {
			prev_buttons = 0;
			prev_lt = false;
			prev_rt = false;
			prev_ls_left = false;
			prev_ls_right = false;
			nav_dir_held = 0;
		}

		// v1.6.6 thermal: during heavy Karaoke load render every 2nd frame;
		// at critical heat every 3rd frame. Skipped frames sleep instead of
		// spinning (present_begin vsync wait is skipped, so sleep is required).
		{
			bool heavy_k = (app.modal_mode == UI_MODAL_KARAOKE) &&
				(snap.state == AUDIO_STATE_PLAYING || snap.mic_active);
			int div = (app.heat_level >= 2) ? 3 : (heavy_k ? 2 : 1);
			if (div <= 1 || (frame_no % (uint32_t)div) == 0u) {
				ui_gpu_render_frame(ui, &browser, &snap, &app);
			} else {
				xsdk_thread_sleep(12);
			}
			frame_no++;
		}
	}

	web_cast_destroy(web_cast);
		lyrics_destroy(lyrics);
		ftp_server_destroy(ftp);
	cover_net_destroy(cover_net);
	free(auto_tried);
	free(app.covers);
	free(art_staging);
	audio_engine_destroy(audio);
	browser_shutdown(&browser);
	ui_gpu_close(ui);
	return 0;
}
