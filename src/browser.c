#include "browser.h"
#include "metadata.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int strcasecmp_ascii(const char *a, const char *b)
{
	while (*a && *b) {
		int ca = tolower((unsigned char)*a);
		int cb = tolower((unsigned char)*b);
		if (ca != cb)
			return ca - cb;
		a++;
		b++;
	}
	return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static bool ends_with_ci(const char *s, const char *ext)
{
	size_t sl = strlen(s);
	size_t el = strlen(ext);
	if (sl < el)
		return false;
	return strcasecmp_ascii(s + sl - el, ext) == 0;
}

AudioFormat browser_detect_format(const char *filename)
{
	if (!filename || !filename[0])
		return AUDIO_FMT_NONE;
	if (ends_with_ci(filename, ".mp3"))
		return AUDIO_FMT_MP3;
	if (ends_with_ci(filename, ".flac"))
		return AUDIO_FMT_FLAC;
	if (ends_with_ci(filename, ".wav"))
		return AUDIO_FMT_WAV;
	if (ends_with_ci(filename, ".ogg"))
		return AUDIO_FMT_OGG;
	return AUDIO_FMT_NONE;
}

const char *browser_format_label(AudioFormat fmt)
{
	switch (fmt) {
	case AUDIO_FMT_MP3:  return "MP3";
	case AUDIO_FMT_FLAC: return "FLAC";
	case AUDIO_FMT_WAV:  return "WAV";
	case AUDIO_FMT_OGG:  return "OGG";
	case AUDIO_FMT_PCM:  return "STREAM";
	default:             return "";
	}
}

const char *browser_view_mode_label(BrowserViewMode mode)
{
	switch (mode) {
	case VIEW_FOLDERS:   return "PASTAS";
	case VIEW_ALL_SONGS: return "MÚSICAS";
	case VIEW_ARTISTS:   return "ARTISTAS";
	case VIEW_GENRES:    return "RITMOS";
	case VIEW_PLAYLISTS: return "PLAYLISTS";
	default:             return "PASTAS";
	}
}

static bool is_skipped_dir_name(const char *name)
{
	if (!name || name[0] == '\0' || name[0] == '.')
		return true;
	if (strcasecmp_ascii(name, "$RECYCLE.BIN") == 0)
		return true;
	if (strcasecmp_ascii(name, "System Volume Information") == 0)
		return true;
	if (strcasecmp_ascii(name, "Wave360_Playlists") == 0)
		return true;
	return false;
}

static void join_path(char *out, size_t out_size, const char *dir, const char *name)
{
	size_t dl = strlen(dir);
	if (dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\')) {
		snprintf(out, out_size, "%s%s", dir, name);
	} else {
		snprintf(out, out_size, "%s/%s", dir, name);
	}
}

static int compare_entries(const void *pa, const void *pb)
{
	const BrowserEntry *a = (const BrowserEntry *)pa;
	const BrowserEntry *b = (const BrowserEntry *)pb;
	if (a->is_dir != b->is_dir)
		return a->is_dir ? -1 : 1;
	return strcasecmp_ascii(a->name, b->name);
}

static int compare_group_entries(const void *pa, const void *pb)
{
	const BrowserEntry *a = (const BrowserEntry *)pa;
	const BrowserEntry *b = (const BrowserEntry *)pb;
	// Push "Desconhecido" / "Outros" to the very bottom of Artist / Rhythm lists
	bool a_unk = (strcasecmp_ascii(a->name, "Artista Desconhecido") == 0 ||
	              strcasecmp_ascii(a->name, "Outros") == 0 ||
	              strncasecmp(a->name, "Sem Ritmo", 9) == 0);
	bool b_unk = (strcasecmp_ascii(b->name, "Artista Desconhecido") == 0 ||
	              strcasecmp_ascii(b->name, "Outros") == 0 ||
	              strncasecmp(b->name, "Sem Ritmo", 9) == 0);
	if (a_unk != b_unk)
		return a_unk ? 1 : -1;
	return strcasecmp_ascii(a->name, b->name);
}

static bool ensure_capacity(BrowserEntry **arr, int *cap, int needed)
{
	if (needed <= *cap)
		return true;
	int new_cap = (*cap == 0) ? 256 : (*cap * 2);
	while (new_cap < needed)
		new_cap *= 2;
	BrowserEntry *grown = (BrowserEntry *)realloc(*arr, (size_t)new_cap * sizeof(BrowserEntry));
	if (!grown)
		return false;
	*arr = grown;
	*cap = new_cap;
	return true;
}

static bool ensure_tag_capacity(BrowserTagIndex *ti, int needed)
{
	if (needed <= ti->capacity)
		return true;
	int new_cap = (ti->capacity == 0) ? 128 : (ti->capacity * 2);
	while (new_cap < needed)
		new_cap *= 2;
	BrowserTrackTags *grown = (BrowserTrackTags *)realloc(ti->tags, (size_t)new_cap * sizeof(BrowserTrackTags));
	if (!grown)
		return false;
	memset(grown + ti->capacity, 0, (size_t)(new_cap - ti->capacity) * sizeof(BrowserTrackTags));
	ti->tags = grown;
	ti->capacity = new_cap;
	return true;
}

static void tag_index_reset(Browser *b)
{
	b->tag_index.next_idx = 0;
	b->tag_index.tagged_count = 0;
	b->tag_index.active = false;
	b->tag_index.done = false;
	b->tag_index.cache_loaded = false;
	b->tag_index.cache_dirty = false;
	b->tag_index.dirty_since_rebuild = 0;
	if (b->tag_index.tags && b->tag_index.capacity > 0) {
		memset(b->tag_index.tags, 0, (size_t)b->tag_index.capacity * sizeof(BrowserTrackTags));
	}
}

void browser_init(Browser *b)
{
	memset(b, 0, sizeof(*b));
	b->active_drive = -1;
	b->active_playlist = -1;
	b->view_mode = VIEW_FOLDERS;
	playlists_init(&b->playlists);
}

void browser_scan_stop(Browser *b)
{
	if (!b)
		return;
	for (int i = 0; i < b->scanner.depth; i++) {
		if (b->scanner.dir_handles[i]) {
			closedir((DIR *)b->scanner.dir_handles[i]);
			b->scanner.dir_handles[i] = NULL;
		}
	}
	b->scanner.depth = 0;
	b->scanner.active = false;
}

void browser_shutdown(Browser *b)
{
	if (!b)
		return;
	browser_scan_stop(b);
	free(b->entries);
	b->entries = NULL;
	b->entry_count = 0;
	b->entry_capacity = 0;

	free(b->view_entries);
	b->view_entries = NULL;
	b->view_count = 0;
	b->view_capacity = 0;

	free(b->scanner.tracks);
	b->scanner.tracks = NULL;
	b->scanner.count = 0;
	b->scanner.capacity = 0;

	free(b->tag_index.tags);
	b->tag_index.tags = NULL;
	b->tag_index.capacity = 0;

	free(b->queue.paths);
	b->queue.paths = NULL;
	b->queue.count = 0;
	b->queue.capacity = 0;

	playlists_shutdown(&b->playlists);
}

static bool probe_drive(const char *root)
{
	DIR *d = opendir(root);
	if (!d)
		return false;
	closedir(d);
	return true;
}

void browser_detect_drives(Browser *b)
{
	static const struct {
		const char *root;
		const char *label;
	} candidates[] = {
		{ "usb0:/", "USB 1" },
		{ "usb1:/", "USB 2" },
		{ "usb2:/", "USB 3" },
		{ "hdd:/",  "HD Interno" },
		{ "mu0:/",  "Memória 1" },
		{ "mu1:/",  "Memória 2" },
		{ "game:/", "Pasta App" },
	};

	b->drive_count = 0;
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if (b->drive_count >= BROWSER_MAX_DRIVES)
			break;
		if (probe_drive(candidates[i].root)) {
			BrowserDrive *drv = &b->drives[b->drive_count++];
			snprintf(drv->root, sizeof(drv->root), "%s", candidates[i].root);
			snprintf(drv->label, sizeof(drv->label), "%s", candidates[i].label);
			drv->available = true;
		}
	}

	if (b->drive_count > 0) {
		browser_select_drive(b, 0);
	} else {
		b->active_drive = -1;
		b->current_dir[0] = '\0';
		b->entry_count = 0;
		b->view_count = 0;
		b->cursor = 0;
		b->scroll_top = 0;
	}
}

void browser_set_custom_drive(Browser *b, const char *root, const char *label)
{
	b->drive_count = 1;
	snprintf(b->drives[0].root, sizeof(b->drives[0].root), "%s", root);
	snprintf(b->drives[0].label, sizeof(b->drives[0].label), "%s", label);
	b->drives[0].available = true;
	browser_select_drive(b, 0);
}

static void start_scan_for_drive(Browser *b, const char *root)
{
	browser_scan_stop(b);
	tag_index_reset(b);
	b->scanner.count = 0;
	b->scanner.dirs_visited = 0;
	b->scanner.done = false;
	snprintf(b->scanner.drive_root, sizeof(b->scanner.drive_root), "%s", root);

	DIR *d = opendir(root);
	if (!d) {
		b->scanner.done = true;
		return;
	}
	snprintf(b->scanner.dir_queue[0], BROWSER_MAX_PATH, "%s", root);
	b->scanner.dir_handles[0] = d;
	b->scanner.depth = 1;
	b->scanner.active = true;
}

static void ensure_scan_started(Browser *b)
{
	if (!b || b->active_drive < 0 || b->active_drive >= b->drive_count)
		return;
	const char *root = b->drives[b->active_drive].root;
	if (!b->scanner.active && (!b->scanner.done || strcmp(b->scanner.drive_root, root) != 0)) {
		start_scan_for_drive(b, root);
	}
}

// ---------------------------------------------------------------------------
// On-drive Tag Cache (<drive_root>Wave360_Cache.tsv) for instant repeat loads
// ---------------------------------------------------------------------------
typedef struct {
	char *path;
	char artist[BROWSER_TAG_ARTIST_MAX];
	char genre[BROWSER_TAG_GENRE_MAX];
} CacheRow;

static int compare_cache_row(const void *pa, const void *pb)
{
	const CacheRow *a = (const CacheRow *)pa;
	const CacheRow *b = (const CacheRow *)pb;
	return strcmp(a->path, b->path);
}

static void sanitize_tsv_field(const char *src, char *dst, size_t cap)
{
	size_t o = 0;
	for (size_t i = 0; src[i] && o + 1 < cap; i++) {
		char c = src[i];
		if (c == '\t' || c == '\r' || c == '\n')
			c = ' ';
		dst[o++] = c;
	}
	dst[o] = '\0';
}

static void load_tag_cache_from_drive(Browser *b)
{
	if (!b || b->tag_index.cache_loaded || b->scanner.count <= 0)
		return;
	b->tag_index.cache_loaded = true;

	if (!ensure_tag_capacity(&b->tag_index, b->scanner.count))
		return;

	char cache_path[BROWSER_MAX_PATH];
	join_path(cache_path, sizeof(cache_path), b->scanner.drive_root, "Wave360_Cache.tsv");
	FILE *f = fopen(cache_path, "rb");
	if (!f)
		return;

	CacheRow *rows = NULL;
	int row_count = 0;
	int row_cap = 0;

	char line[BROWSER_MAX_PATH + 200];
	while (fgets(line, sizeof(line), f)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		if (len == 0)
			continue;

		char *tab1 = strchr(line, '\t');
		if (!tab1)
			continue;
		*tab1 = '\0';
		char *tab2 = strchr(tab1 + 1, '\t');
		if (!tab2)
			continue;
		*tab2 = '\0';

		if (row_count >= row_cap) {
			int ncap = (row_cap == 0) ? 256 : (row_cap * 2);
			CacheRow *grown = (CacheRow *)realloc(rows, (size_t)ncap * sizeof(CacheRow));
			if (!grown)
				break;
			rows = grown;
			row_cap = ncap;
		}
		size_t plen = strlen(line);
		char *pcopy = (char *)malloc(plen + 1);
		if (!pcopy)
			break;
		memcpy(pcopy, line, plen + 1);

		CacheRow *r = &rows[row_count++];
		r->path = pcopy;
		snprintf(r->artist, sizeof(r->artist), "%s", tab1 + 1);
		snprintf(r->genre, sizeof(r->genre), "%s", tab2 + 1);
	}
	fclose(f);

	if (row_count > 1)
		qsort(rows, (size_t)row_count, sizeof(CacheRow), compare_cache_row);

	if (row_count > 0) {
		for (int i = 0; i < b->scanner.count; i++) {
			CacheRow key;
			key.path = b->scanner.tracks[i].path;
			CacheRow *found = (CacheRow *)bsearch(&key, rows, (size_t)row_count, sizeof(CacheRow), compare_cache_row);
			if (found && found->artist[0]) {
				char genre2[BROWSER_TAG_GENRE_MAX];
				genre2[0] = '\0';
				// Reclassify genres cached by older versions: unify
				// synonyms/accents, rescue generic/"Sem Ritmo" rows via
				// the folder name. No audio file is re-read here.
				if (!metadata_canonical_genre(found->genre, genre2, sizeof(genre2))) {
					genre2[0] = '\0';
					metadata_infer_genre_from_path(b->scanner.tracks[i].path, genre2, sizeof(genre2));
				}
				if (!genre2[0])
					metadata_genre_fallback_label(b->scanner.tracks[i].path, genre2, sizeof(genre2));
				if (!genre2[0])
					snprintf(genre2, sizeof(genre2), "%s", found->genre);
				if (genre2[0] && strcasecmp_ascii(genre2, found->genre) != 0)
					b->tag_index.cache_dirty = true;
				if (genre2[0]) {
					snprintf(b->tag_index.tags[i].artist, BROWSER_TAG_ARTIST_MAX, "%s", found->artist);
					snprintf(b->tag_index.tags[i].genre, BROWSER_TAG_GENRE_MAX, "%s", genre2);
					b->tag_index.tags[i].tagged = true;
					b->tag_index.tagged_count++;
				}
			}
		}
	}

	for (int i = 0; i < row_count; i++)
		free(rows[i].path);
	free(rows);
}

static void save_tag_cache_to_drive(const Browser *b)
{
	if (!b || !b->scanner.drive_root[0] || !b->tag_index.tags || b->scanner.count <= 0)
		return;
	char cache_path[BROWSER_MAX_PATH];
	join_path(cache_path, sizeof(cache_path), b->scanner.drive_root, "Wave360_Cache.tsv");
	FILE *f = fopen(cache_path, "wb");
	if (!f)
		return;

	char a_clean[BROWSER_TAG_ARTIST_MAX];
	char g_clean[BROWSER_TAG_GENRE_MAX];
	for (int i = 0; i < b->scanner.count && i < b->tag_index.capacity; i++) {
		if (!b->tag_index.tags[i].tagged)
			continue;
		sanitize_tsv_field(b->tag_index.tags[i].artist, a_clean, sizeof(a_clean));
		sanitize_tsv_field(b->tag_index.tags[i].genre, g_clean, sizeof(g_clean));
		fprintf(f, "%s\t%s\t%s\n", b->scanner.tracks[i].path, a_clean, g_clean);
	}
	fclose(f);
}

// ---------------------------------------------------------------------------
// Dynamic View Builders (Artists, Genres/Ritmos, Playlists)
// ---------------------------------------------------------------------------
static void build_group_root_list(Browser *b, BrowserEntryKind group_kind)
{
	b->view_count = 0;
	if (!b->tag_index.tags || b->scanner.count <= 0)
		return;

	for (int i = 0; i < b->scanner.count && i < b->tag_index.capacity; i++) {
		if (!b->tag_index.tags[i].tagged)
			continue;
		const char *key = (group_kind == ENTRY_ARTIST) ? b->tag_index.tags[i].artist : b->tag_index.tags[i].genre;
		if (!key[0])
			continue;

		// Linear merge (typical USB has 10..250 distinct artists and 5..40 rhythms -> ultra fast!)
		int found = -1;
		for (int g = 0; g < b->view_count; g++) {
			if (strcasecmp_ascii(b->view_entries[g].name, key) == 0) {
				found = g;
				break;
			}
		}
		if (found >= 0) {
			b->view_entries[found].item_count++;
		} else {
			if (!ensure_capacity(&b->view_entries, &b->view_capacity, b->view_count + 1))
				break;
			BrowserEntry *e = &b->view_entries[b->view_count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->name, sizeof(e->name), "%s", key);
			snprintf(e->path, sizeof(e->path), "%s", key);
			e->kind = group_kind;
			e->is_dir = false;
			e->format = AUDIO_FMT_NONE;
			e->item_count = 1;
			e->playlist_idx = -1;
		}
	}

	if (b->view_count > 1)
		qsort(b->view_entries, (size_t)b->view_count, sizeof(BrowserEntry), compare_group_entries);
}

static void build_group_tracks_list(Browser *b, BrowserEntryKind group_kind, const char *group_name)
{
	b->view_count = 0;
	if (!b->tag_index.tags || !group_name || !group_name[0])
		return;

	for (int i = 0; i < b->scanner.count && i < b->tag_index.capacity; i++) {
		if (!b->tag_index.tags[i].tagged)
			continue;
		const char *key = (group_kind == ENTRY_ARTIST) ? b->tag_index.tags[i].artist : b->tag_index.tags[i].genre;
		if (strcasecmp_ascii(key, group_name) != 0)
			continue;
		if (!ensure_capacity(&b->view_entries, &b->view_capacity, b->view_count + 1))
			break;
		b->view_entries[b->view_count++] = b->scanner.tracks[i];
	}
	if (b->view_count > 1)
		qsort(b->view_entries, (size_t)b->view_count, sizeof(BrowserEntry), compare_entries);
}

static void build_playlists_root_list(Browser *b)
{
	b->view_count = 0;
	if (!ensure_capacity(&b->view_entries, &b->view_capacity, b->playlists.count + 1))
		return;

	// Row 0: "+ Nova Playlist" action entry
	BrowserEntry *add_e = &b->view_entries[b->view_count++];
	memset(add_e, 0, sizeof(*add_e));
	snprintf(add_e->name, sizeof(add_e->name), "+ Nova Playlist");
	add_e->kind = ENTRY_NEW_PLAYLIST;
	add_e->playlist_idx = -1;

	for (int i = 0; i < b->playlists.count; i++) {
		const Playlist *pl = &b->playlists.lists[i];
		BrowserEntry *e = &b->view_entries[b->view_count++];
		memset(e, 0, sizeof(*e));
		snprintf(e->name, sizeof(e->name), "%s", pl->name);
		snprintf(e->path, sizeof(e->path), "%s", pl->file_path);
		e->kind = ENTRY_PLAYLIST;
		e->item_count = pl->track_count;
		e->playlist_idx = i;
	}
}

static void build_playlist_tracks_list(Browser *b, int pl_idx)
{
	b->view_count = 0;
	if (pl_idx < 0 || pl_idx >= b->playlists.count)
		return;
	const Playlist *pl = &b->playlists.lists[pl_idx];
	if (!ensure_capacity(&b->view_entries, &b->view_capacity, pl->track_count))
		return;
	for (int i = 0; i < pl->track_count; i++) {
		BrowserEntry *e = &b->view_entries[b->view_count++];
		memset(e, 0, sizeof(*e));
		snprintf(e->name, sizeof(e->name), "%s", pl->tracks[i].name);
		snprintf(e->path, sizeof(e->path), "%s", pl->tracks[i].path);
		e->kind = ENTRY_TRACK;
		e->is_dir = false;
		e->format = browser_detect_format(pl->tracks[i].path);
		e->playlist_idx = pl_idx;
	}
}

void browser_refresh_view(Browser *b)
{
	if (!b)
		return;
	if (b->view_mode == VIEW_ARTISTS) {
		if (b->in_group)
			build_group_tracks_list(b, ENTRY_ARTIST, b->active_group);
		else
			build_group_root_list(b, ENTRY_ARTIST);
	} else if (b->view_mode == VIEW_GENRES) {
		if (b->in_group)
			build_group_tracks_list(b, ENTRY_GENRE, b->active_group);
		else
			build_group_root_list(b, ENTRY_GENRE);
	} else if (b->view_mode == VIEW_PLAYLISTS) {
		if (b->in_group && b->active_playlist >= 0 && b->active_playlist < b->playlists.count) {
			build_playlist_tracks_list(b, b->active_playlist);
		} else {
			b->in_group = false;
			b->active_playlist = -1;
			build_playlists_root_list(b);
		}
	}

	int cnt = 0;
	browser_items(b, &cnt);
	if (cnt <= 0) {
		b->cursor = 0;
		b->scroll_top = 0;
	} else {
		if (b->cursor < 0)
			b->cursor = 0;
		if (b->cursor >= cnt)
			b->cursor = cnt - 1;
		if (b->scroll_top < 0)
			b->scroll_top = 0;
		if (b->scroll_top > b->cursor)
			b->scroll_top = b->cursor;
	}
}

bool browser_select_drive(Browser *b, int drive_idx)
{
	if (!b || drive_idx < 0 || drive_idx >= b->drive_count)
		return false;
	b->active_drive = drive_idx;
	b->stack_depth = 0;
	b->in_group = false;
	b->active_group[0] = '\0';
	b->active_playlist = -1;
	browser_scan_stop(b);
	tag_index_reset(b);
	b->scanner.count = 0;
	b->scanner.done = false;
	b->scanner.drive_root[0] = '\0';
	b->view_count = 0;

	const char *root = b->drives[drive_idx].root;
	playlists_load_drive(&b->playlists, root);

	bool ok = browser_open_dir(b, root, 0);
	if (b->view_mode == VIEW_ALL_SONGS || b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES) {
		start_scan_for_drive(b, root);
		if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)
			b->tag_index.active = true;
		b->cursor = 0;
		b->scroll_top = 0;
	} else if (b->view_mode == VIEW_PLAYLISTS) {
		browser_refresh_view(b);
		b->cursor = 0;
		b->scroll_top = 0;
	}
	return ok;
}

static bool entry_is_dir(const struct dirent *ent, const char *full_path)
{
#ifdef DT_DIR
	if (ent->d_type == DT_DIR)
		return true;
	if (ent->d_type == DT_REG)
		return false;
#endif
	struct stat st;
	if (stat(full_path, &st) == 0 && S_ISDIR(st.st_mode))
		return true;
	return false;
}

bool browser_open_dir(Browser *b, const char *dir_path, int initial_cursor)
{
	if (!b || !dir_path)
		return false;

	DIR *d = opendir(dir_path);
	if (!d)
		return false;

	snprintf(b->current_dir, sizeof(b->current_dir), "%s", dir_path);
	b->entry_count = 0;

	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (!ent->d_name[0])
			continue;

		char full[BROWSER_MAX_PATH];
		join_path(full, sizeof(full), dir_path, ent->d_name);

		bool is_dir = entry_is_dir(ent, full);
		if (is_dir) {
			if (is_skipped_dir_name(ent->d_name))
				continue;
			if (!ensure_capacity(&b->entries, &b->entry_capacity, b->entry_count + 1))
				break;
			BrowserEntry *e = &b->entries[b->entry_count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
			snprintf(e->path, sizeof(e->path), "%s", full);
			e->is_dir = true;
			e->kind = ENTRY_DIR;
			e->format = AUDIO_FMT_NONE;
			e->playlist_idx = -1;
		} else {
			if (ent->d_name[0] == '.')
				continue;
			AudioFormat fmt = browser_detect_format(ent->d_name);
			if (fmt == AUDIO_FMT_NONE)
				continue;
			if (!ensure_capacity(&b->entries, &b->entry_capacity, b->entry_count + 1))
				break;
			BrowserEntry *e = &b->entries[b->entry_count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
			snprintf(e->path, sizeof(e->path), "%s", full);
			e->is_dir = false;
			e->kind = ENTRY_TRACK;
			e->format = fmt;
			e->playlist_idx = -1;
		}
	}
	closedir(d);

	if (b->entry_count > 1)
		qsort(b->entries, (size_t)b->entry_count, sizeof(BrowserEntry), compare_entries);

	if (initial_cursor < 0)
		initial_cursor = 0;
	if (initial_cursor >= b->entry_count)
		initial_cursor = b->entry_count > 0 ? b->entry_count - 1 : 0;
	b->cursor = initial_cursor;
	b->scroll_top = 0;
	return true;
}

bool browser_enter_selected(Browser *b)
{
	if (!b)
		return false;
	const BrowserEntry *sel_ptr = browser_selected(b);
	if (!sel_ptr)
		return false;
	BrowserEntry sel = *sel_ptr;

	if (b->view_mode == VIEW_FOLDERS && sel.kind == ENTRY_DIR) {
		if (b->stack_depth < BROWSER_MAX_DEPTH) {
			snprintf(b->stack[b->stack_depth].path, BROWSER_MAX_PATH, "%s", b->current_dir);
			b->stack[b->stack_depth].saved_cursor = b->cursor;
			b->stack_depth++;
		}
		if (!browser_open_dir(b, sel.path, 0)) {
			if (b->stack_depth > 0)
				b->stack_depth--;
			return false;
		}
		return true;
	}

	if ((b->view_mode == VIEW_ARTISTS && sel.kind == ENTRY_ARTIST) ||
	    (b->view_mode == VIEW_GENRES && sel.kind == ENTRY_GENRE)) {
		b->group_saved_cursor = b->cursor;
		b->in_group = true;
		snprintf(b->active_group, sizeof(b->active_group), "%s", sel.name);
		b->cursor = 0;
		b->scroll_top = 0;
		browser_refresh_view(b);
		return true;
	}

	if (b->view_mode == VIEW_PLAYLISTS && sel.kind == ENTRY_PLAYLIST) {
		b->group_saved_cursor = b->cursor;
		b->in_group = true;
		b->active_playlist = sel.playlist_idx;
		snprintf(b->active_group, sizeof(b->active_group), "%s", sel.name);
		b->cursor = 0;
		b->scroll_top = 0;
		browser_refresh_view(b);
		return true;
	}

	return false;
}

bool browser_go_up(Browser *b)
{
	if (!b)
		return false;

	if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES || b->view_mode == VIEW_PLAYLISTS) {
		if (b->in_group) {
			b->in_group = false;
			b->active_group[0] = '\0';
			b->active_playlist = -1;
			browser_refresh_view(b);
			b->cursor = b->group_saved_cursor;
			int cnt = 0;
			browser_items(b, &cnt);
			if (b->cursor >= cnt)
				b->cursor = cnt > 0 ? cnt - 1 : 0;
			b->scroll_top = b->cursor > 5 ? b->cursor - 5 : 0;
			return true;
		}
		browser_set_view_mode(b, VIEW_FOLDERS);
		return true;
	}

	if (b->view_mode == VIEW_ALL_SONGS) {
		browser_set_view_mode(b, VIEW_FOLDERS);
		return true;
	}

	if (b->stack_depth <= 0)
		return false;

	b->stack_depth--;
	char prev_path[BROWSER_MAX_PATH];
	snprintf(prev_path, sizeof(prev_path), "%s", b->stack[b->stack_depth].path);
	int prev_cursor = b->stack[b->stack_depth].saved_cursor;
	return browser_open_dir(b, prev_path, prev_cursor);
}

void browser_set_view_mode(Browser *b, BrowserViewMode mode)
{
	if (!b || mode < 0 || mode >= VIEW_MODE_COUNT)
		return;
	if (b->view_mode == mode && !b->in_group)
		return;

	b->view_mode = mode;
	b->flat_mode = (mode == VIEW_ALL_SONGS);
	b->in_group = false;
	b->active_group[0] = '\0';
	b->active_playlist = -1;
	b->cursor = 0;
	b->scroll_top = 0;

	if (mode == VIEW_ALL_SONGS || mode == VIEW_ARTISTS || mode == VIEW_GENRES) {
		ensure_scan_started(b);
		if (mode == VIEW_ARTISTS || mode == VIEW_GENRES) {
			if (!b->tag_index.done)
				b->tag_index.active = true;
			if (b->scanner.done && !b->tag_index.cache_loaded) {
				load_tag_cache_from_drive(b);
			}
			browser_refresh_view(b);
		}
	} else if (mode == VIEW_PLAYLISTS) {
		browser_refresh_view(b);
	}
}

void browser_set_flat_mode(Browser *b, bool flat)
{
	browser_set_view_mode(b, flat ? VIEW_ALL_SONGS : VIEW_FOLDERS);
}

void browser_scan_step(Browser *b, int max_steps)
{
	if (!b || !b->scanner.active || max_steps <= 0)
		return;

	int steps = 0;
	while (steps < max_steps && b->scanner.depth > 0) {
		int top = b->scanner.depth - 1;
		DIR *d = (DIR *)b->scanner.dir_handles[top];
		if (!d) {
			d = opendir(b->scanner.dir_queue[top]);
			if (!d) {
				b->scanner.depth--;
				steps++;
				continue;
			}
			b->scanner.dir_handles[top] = d;
			b->scanner.dirs_visited++;
		}

		struct dirent *ent = readdir(d);
		steps++;
		if (!ent) {
			closedir(d);
			b->scanner.dir_handles[top] = NULL;
			b->scanner.depth--;
			continue;
		}

		if (!ent->d_name[0] || ent->d_name[0] == '.')
			continue;

		char full[BROWSER_MAX_PATH];
		join_path(full, sizeof(full), b->scanner.dir_queue[top], ent->d_name);

		bool is_dir = entry_is_dir(ent, full);
		if (is_dir) {
			if (is_skipped_dir_name(ent->d_name))
				continue;
			if (b->scanner.depth < BROWSER_MAX_DEPTH) {
				int next = b->scanner.depth++;
				snprintf(b->scanner.dir_queue[next], BROWSER_MAX_PATH, "%s", full);
				b->scanner.dir_handles[next] = NULL;
			}
		} else {
			if (b->scanner.count >= BROWSER_MAX_SCAN_TRACKS)
				continue;
			AudioFormat fmt = browser_detect_format(ent->d_name);
			if (fmt == AUDIO_FMT_NONE)
				continue;
			if (!ensure_capacity(&b->scanner.tracks, &b->scanner.capacity, b->scanner.count + 1))
				continue;
			BrowserEntry *e = &b->scanner.tracks[b->scanner.count++];
			memset(e, 0, sizeof(*e));
			snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
			snprintf(e->path, sizeof(e->path), "%s", full);
			e->is_dir = false;
			e->kind = ENTRY_TRACK;
			e->format = fmt;
			e->playlist_idx = -1;
		}
	}

	if (b->scanner.depth == 0) {
		b->scanner.active = false;
		b->scanner.done = true;
		if (b->scanner.count > 1) {
			qsort(b->scanner.tracks, (size_t)b->scanner.count, sizeof(BrowserEntry), compare_entries);
		}
		if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES) {
			b->tag_index.active = true;
		}
	}
}

void browser_tag_step(Browser *b, int max_tracks)
{
	if (!b || !b->tag_index.active || !b->scanner.done || max_tracks <= 0)
		return;

	if (b->scanner.count <= 0) {
		b->tag_index.active = false;
		b->tag_index.done = true;
		browser_refresh_view(b);
		return;
	}

	if (!b->tag_index.cache_loaded) {
		load_tag_cache_from_drive(b);
		if (b->tag_index.tagged_count > 0 &&
		    (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)) {
			browser_refresh_view(b);
		}
	}

	if (!ensure_tag_capacity(&b->tag_index, b->scanner.count)) {
		b->tag_index.active = false;
		b->tag_index.done = true;
		return;
	}

	int processed = 0;
	while (b->tag_index.next_idx < b->scanner.count && processed < max_tracks) {
		int idx = b->tag_index.next_idx++;
		if (b->tag_index.tags[idx].tagged)
			continue;

		metadata_peek_tags(
			b->scanner.tracks[idx].path,
			b->tag_index.tags[idx].artist, BROWSER_TAG_ARTIST_MAX,
			b->tag_index.tags[idx].genre, BROWSER_TAG_GENRE_MAX);
		b->tag_index.tags[idx].tagged = true;
		b->tag_index.tagged_count++;
		b->tag_index.cache_dirty = true;
		b->tag_index.dirty_since_rebuild++;
		processed++;
	}

	if (b->tag_index.next_idx >= b->scanner.count) {
		b->tag_index.active = false;
		b->tag_index.done = true;
		if (b->tag_index.cache_dirty) {
			save_tag_cache_to_drive(b);
			b->tag_index.cache_dirty = false;
		}
		if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)
			browser_refresh_view(b);
	} else if (b->tag_index.dirty_since_rebuild >= 12) {
		b->tag_index.dirty_since_rebuild = 0;
		if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)
			browser_refresh_view(b);
	}
}

void browser_step(Browser *b, int scan_steps, int tag_steps)
{
	if (!b)
		return;
	if (b->scanner.active) {
		browser_scan_step(b, scan_steps);
	} else if (b->tag_index.active && (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)) {
		browser_tag_step(b, tag_steps);
	}
}

bool browser_is_indexing(const Browser *b, int *out_done, int *out_total)
{
	if (!b)
		return false;
	if (b->scanner.active && (b->view_mode == VIEW_ALL_SONGS || b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)) {
		if (out_done) *out_done = b->scanner.count;
		if (out_total) *out_total = 0;
		return true;
	}
	if (b->tag_index.active && (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES)) {
		if (out_done) *out_done = b->tag_index.tagged_count;
		if (out_total) *out_total = b->scanner.count;
		return true;
	}
	return false;
}

int browser_collect_group_tracks(
	const Browser *b, BrowserEntryKind group_kind, const char *group_name,
	const char **out_paths, int max_paths)
{
	if (!b || !b->tag_index.tags || !group_name || !group_name[0] || !out_paths || max_paths <= 0)
		return 0;
	int n = 0;
	for (int i = 0; i < b->scanner.count && i < b->tag_index.capacity && n < max_paths; i++) {
		if (!b->tag_index.tags[i].tagged)
			continue;
		const char *key = (group_kind == ENTRY_ARTIST) ? b->tag_index.tags[i].artist : b->tag_index.tags[i].genre;
		if (strcasecmp_ascii(key, group_name) == 0) {
			out_paths[n++] = b->scanner.tracks[i].path;
		}
	}
	return n;
}

int browser_collect_view_tracks(
	const Browser *b,
	const char **out_paths, int max_paths)
{
	if (!b || !out_paths || max_paths <= 0)
		return 0;
	int count = 0;
	const BrowserEntry *items = browser_items(b, &count);
	if (!items || count <= 0)
		return 0;
	int n = 0;
	for (int i = 0; i < count && n < max_paths; i++) {
		if (items[i].kind == ENTRY_TRACK && items[i].path[0])
			out_paths[n++] = items[i].path;
	}
	return n;
}

static int compare_path_bufs(const void *pa, const void *pb)
{
	return strcasecmp_ascii((const char *)pa, (const char *)pb);
}

int browser_collect_dir_tracks(
	const char *dir_path, bool recursive,
	char (*out_paths)[BROWSER_MAX_PATH], int max_paths)
{
	if (!dir_path || !dir_path[0] || !out_paths || max_paths <= 0)
		return 0;

	typedef struct {
		char dir[BROWSER_MAX_PATH];
		DIR *handle;
	} DirWalkFrame;

	DirWalkFrame *stack = (DirWalkFrame *)calloc(BROWSER_MAX_DEPTH, sizeof(DirWalkFrame));
	if (!stack)
		return 0;

	int depth = 0;
	snprintf(stack[0].dir, sizeof(stack[0].dir), "%s", dir_path);
	stack[0].handle = opendir(dir_path);
	if (!stack[0].handle) {
		free(stack);
		return 0;
	}
	depth = 1;

	int n = 0;
	int dirs_visited = 0;

	while (depth > 0 && n < max_paths) {
		DirWalkFrame *top = &stack[depth - 1];
		struct dirent *ent = readdir(top->handle);
		if (!ent) {
			closedir(top->handle);
			top->handle = NULL;
			depth--;
			continue;
		}
		if (!ent->d_name[0] || ent->d_name[0] == '.')
			continue;

		char full[BROWSER_MAX_PATH];
		join_path(full, sizeof(full), top->dir, ent->d_name);

		bool is_dir = entry_is_dir(ent, full);
		if (is_dir) {
			if (!recursive || is_skipped_dir_name(ent->d_name))
				continue;
			if (depth < BROWSER_MAX_DEPTH && dirs_visited < 512) {
				DIR *sub = opendir(full);
				if (sub) {
					snprintf(stack[depth].dir, sizeof(stack[depth].dir), "%s", full);
					stack[depth].handle = sub;
					depth++;
					dirs_visited++;
				}
			}
		} else {
			if (browser_detect_format(ent->d_name) != AUDIO_FMT_NONE) {
				snprintf(out_paths[n], BROWSER_MAX_PATH, "%s", full);
				n++;
			}
		}
	}

	while (depth > 0) {
		depth--;
		if (stack[depth].handle)
			closedir(stack[depth].handle);
	}
	free(stack);

	if (n > 1)
		qsort(out_paths, (size_t)n, BROWSER_MAX_PATH, compare_path_bufs);
	return n;
}

const BrowserEntry *browser_items(const Browser *b, int *out_count)
{
	if (!b) {
		if (out_count)
			*out_count = 0;
		return NULL;
	}
	if (b->view_mode == VIEW_ALL_SONGS) {
		if (out_count)
			*out_count = b->scanner.count;
		return b->scanner.tracks;
	}
	if (b->view_mode == VIEW_ARTISTS || b->view_mode == VIEW_GENRES || b->view_mode == VIEW_PLAYLISTS) {
		if (out_count)
			*out_count = b->view_count;
		return b->view_entries;
	}
	if (out_count)
		*out_count = b->entry_count;
	return b->entries;
}

const BrowserEntry *browser_selected(const Browser *b)
{
	int count = 0;
	const BrowserEntry *items = browser_items(b, &count);
	if (!items || count <= 0 || b->cursor < 0 || b->cursor >= count)
		return NULL;
	return &items[b->cursor];
}

void browser_set_cursor(Browser *b, int index, int visible_rows)
{
	int count = 0;
	browser_items(b, &count);
	if (count <= 0) {
		b->cursor = 0;
		b->scroll_top = 0;
		return;
	}
	if (index < 0)
		index = 0;
	if (index >= count)
		index = count - 1;
	b->cursor = index;

	if (visible_rows < 1)
		visible_rows = 1;
	if (b->cursor < b->scroll_top)
		b->scroll_top = b->cursor;
	if (b->cursor >= b->scroll_top + visible_rows)
		b->scroll_top = b->cursor - visible_rows + 1;
	if (b->scroll_top < 0)
		b->scroll_top = 0;
}

void browser_move_cursor(Browser *b, int delta, int visible_rows)
{
	int count = 0;
	browser_items(b, &count);
	if (count <= 0) {
		b->cursor = 0;
		b->scroll_top = 0;
		return;
	}
	int next = b->cursor + delta;
	if (next < 0)
		next = (delta == -1) ? (count - 1) : 0;
	else if (next >= count)
		next = (delta == 1) ? 0 : (count - 1);
	browser_set_cursor(b, next, visible_rows);
}

void browser_capture_play_queue(Browser *b)
{
	if (!b)
		return;
	int count = 0;
	const BrowserEntry *items = browser_items(b, &count);
	if (!items || count <= 0)
		return;

	int audio_cnt = 0;
	for (int i = 0; i < count; i++) {
		if (items[i].kind == ENTRY_TRACK)
			audio_cnt++;
	}
	if (audio_cnt == 0)
		return;

	if (audio_cnt > b->queue.capacity) {
		int ncap = (b->queue.capacity == 0) ? 256 : b->queue.capacity;
		while (ncap < audio_cnt)
			ncap *= 2;
		char (*grown)[BROWSER_MAX_PATH] = (char (*)[BROWSER_MAX_PATH])realloc(
			b->queue.paths, (size_t)ncap * BROWSER_MAX_PATH);
		if (!grown)
			return;
		b->queue.paths = grown;
		b->queue.capacity = ncap;
	}

	b->queue.count = 0;
	b->queue.current_index = -1;
	for (int i = 0; i < count; i++) {
		if (items[i].kind == ENTRY_TRACK) {
			if (i == b->cursor)
				b->queue.current_index = b->queue.count;
			snprintf(b->queue.paths[b->queue.count++], BROWSER_MAX_PATH, "%s", items[i].path);
		}
	}
}

int browser_find_path(const Browser *b, const char *path)
{
	if (!b || !path || !path[0])
		return -1;
	int count = 0;
	const BrowserEntry *items = browser_items(b, &count);
	for (int i = 0; i < count; i++) {
		if (items[i].kind == ENTRY_TRACK && strcmp(items[i].path, path) == 0)
			return i;
	}
	return -1;
}

static uint32_t xorshift32(uint32_t *state)
{
	uint32_t x = *state;
	if (x == 0)
		x = 0x57563336u;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

const char *browser_pick_next_path(
	Browser *b, const char *current_path, bool shuffle, int repeat_mode, int direction, uint32_t *rng_state)
{
	if (!b)
		return NULL;

	// Prefer the active playback queue if populated (keeps playlists/artists playing across tab switches)
	if (b->queue.count > 0 && b->queue.paths) {
		int n = b->queue.count;
		int cur = -1;
		if (current_path && current_path[0]) {
			if (b->queue.current_index >= 0 && b->queue.current_index < n &&
			    strcmp(b->queue.paths[b->queue.current_index], current_path) == 0) {
				cur = b->queue.current_index;
			} else {
				for (int i = 0; i < n; i++) {
					if (strcmp(b->queue.paths[i], current_path) == 0) {
						cur = i;
						break;
					}
				}
			}
		}
		if (repeat_mode == 2 && direction == 0 && cur >= 0) {
			b->queue.current_index = cur;
			return b->queue.paths[cur];
		}

		if (shuffle && n > 1 && rng_state) {
			for (int attempt = 0; attempt < 8; attempt++) {
				int pick = (int)(xorshift32(rng_state) % (uint32_t)n);
				if (pick != cur) {
					b->queue.current_index = pick;
					return b->queue.paths[pick];
				}
			}
		}

		int step = (direction < 0) ? -1 : 1;
		if (cur < 0) {
			int pick = (step > 0) ? 0 : (n - 1);
			b->queue.current_index = pick;
			return b->queue.paths[pick];
		}
		int next = cur + step;
		if (next >= 0 && next < n) {
			b->queue.current_index = next;
			return b->queue.paths[next];
		}
		if (repeat_mode >= 1 || direction != 0) {
			int pick = (step > 0) ? 0 : (n - 1);
			b->queue.current_index = pick;
			return b->queue.paths[pick];
		}
		return NULL;
	}

	// Fallback to current view list
	int idx = browser_pick_next_track(b, current_path, shuffle, repeat_mode, direction, rng_state);
	if (idx < 0)
		return NULL;
	int cnt = 0;
	const BrowserEntry *items = browser_items(b, &cnt);
	if (!items || idx >= cnt)
		return NULL;
	return items[idx].path;
}

int browser_pick_next_track(
	const Browser *b, const char *current_path, bool shuffle, int repeat_mode, int direction, uint32_t *rng_state)
{
	int count = 0;
	const BrowserEntry *items = browser_items(b, &count);
	if (!items || count <= 0)
		return -1;

	int first_audio = -1;
	int last_audio = -1;
	int audio_count = 0;
	int cur = -1;
	for (int i = 0; i < count; i++) {
		if (items[i].kind == ENTRY_TRACK) {
			if (first_audio < 0)
				first_audio = i;
			last_audio = i;
			audio_count++;
			if (current_path && strcmp(items[i].path, current_path) == 0)
				cur = i;
		}
	}
	if (audio_count == 0)
		return -1;

	if (repeat_mode == 2 && direction == 0 && cur >= 0)
		return cur;

	if (shuffle && audio_count > 1 && rng_state) {
		for (int attempt = 0; attempt < 8; attempt++) {
			int pick_nth = (int)(xorshift32(rng_state) % (uint32_t)audio_count);
			int seen = 0;
			for (int i = 0; i < count; i++) {
				if (items[i].kind == ENTRY_TRACK) {
					if (seen == pick_nth) {
						if (i != cur)
							return i;
						break;
					}
					seen++;
				}
			}
		}
	}

	int step = (direction < 0) ? -1 : 1;
	if (cur < 0)
		return (step > 0) ? first_audio : last_audio;

	int idx = cur + step;
	while (idx >= 0 && idx < count) {
		if (items[idx].kind == ENTRY_TRACK)
			return idx;
		idx += step;
	}

	if (repeat_mode >= 1 || direction != 0) {
		return (step > 0) ? first_audio : last_audio;
	}
	return -1;
}
