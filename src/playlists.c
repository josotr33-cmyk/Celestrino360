#include "playlists.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int pl_strcasecmp(const char *a, const char *b)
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
	return pl_strcasecmp(s + sl - el, ext) == 0;
}

static void extract_basename(const char *path, char *out, size_t cap)
{
	const char *s = strrchr(path, '/');
	const char *b = strrchr(path, '\\');
	if (b && (!s || b > s))
		s = b;
	s = s ? (s + 1) : path;
	snprintf(out, cap, "%s", s);
}

static void sanitize_playlist_name(const char *raw, char *out, size_t cap)
{
	if (!out || cap < 2)
		return;
	size_t pos = 0;
	if (raw) {
		for (const char *p = raw; *p && pos + 1 < cap; p++) {
			unsigned char c = (unsigned char)*p;
			if (c < 0x20)
				continue;
			if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
			    c == '"' || c == '<' || c == '>' || c == '|')
				continue;
			out[pos++] = (char)c;
		}
	}
	out[pos] = '\0';
	// Trim leading/trailing spaces and dots
	char *s = out;
	while (*s == ' ' || *s == '.')
		s++;
	if (s != out)
		memmove(out, s, strlen(s) + 1);
	size_t n = strlen(out);
	while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.'))
		out[--n] = '\0';
}

static bool ensure_track_cap(Playlist *pl, int needed)
{
	if (needed <= pl->track_capacity)
		return true;
	int nc = (pl->track_capacity == 0) ? 128 : (pl->track_capacity * 2);
	while (nc < needed)
		nc *= 2;
	PlaylistTrack *arr = (PlaylistTrack *)realloc(pl->tracks, (size_t)nc * sizeof(PlaylistTrack));
	if (!arr)
		return false;
	pl->tracks = arr;
	pl->track_capacity = nc;
	return true;
}

static void free_playlist(Playlist *pl)
{
	free(pl->tracks);
	pl->tracks = NULL;
	pl->track_count = 0;
	pl->track_capacity = 0;
}

static void clear_store(PlaylistStore *ps)
{
	for (int i = 0; i < ps->count; i++)
		free_playlist(&ps->lists[i]);
	ps->count = 0;
}

static bool save_playlist_file(const PlaylistStore *ps, const Playlist *pl)
{
	if (!ps || !pl || !pl->file_path[0])
		return false;

	// Ensure Wave360_Playlists directory exists on the drive
	(void)mkdir(ps->dir_path, 0777);

	int fd = open(pl->file_path, O_CREAT | O_WRONLY | O_TRUNC, 0666);
	if (fd < 0)
		return false;

	char io_buf[16384];
	size_t pos = 0;
	static const char hdr[] = "#EXTM3U\n";
	memcpy(io_buf, hdr, sizeof(hdr) - 1);
	pos = sizeof(hdr) - 1;
	bool ok = true;

	for (int i = 0; ok && i < pl->track_count; i++) {
		size_t len = strlen(pl->tracks[i].path);
		if (len == 0)
			continue;
		if (pos + len + 1 > sizeof(io_buf)) {
			if (write(fd, io_buf, pos) != (ssize_t)pos) {
				ok = false;
				break;
			}
			pos = 0;
		}
		memcpy(io_buf + pos, pl->tracks[i].path, len);
		pos += len;
		io_buf[pos++] = '\n';
	}

	if (ok && pos > 0) {
		if (write(fd, io_buf, pos) != (ssize_t)pos)
			ok = false;
	}

	close(fd);
	return ok;
}

static void load_playlist_file(Playlist *pl)
{
	int fd = open(pl->file_path, O_RDONLY);
	if (fd < 0)
		return;

	char buf[4096];
	char line[PLAYLIST_MAX_PATH];
	size_t lpos = 0;
	ssize_t r;

	while ((r = read(fd, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < r; i++) {
			char c = buf[i];
			if (c == '\r')
				continue;
			if (c == '\n') {
				line[lpos] = '\0';
				if (lpos > 0 && line[0] != '#') {
					if (ensure_track_cap(pl, pl->track_count + 1)) {
						PlaylistTrack *t = &pl->tracks[pl->track_count++];
						snprintf(t->path, sizeof(t->path), "%s", line);
						extract_basename(line, t->name, sizeof(t->name));
					}
				}
				lpos = 0;
			} else if (lpos + 1 < sizeof(line)) {
				line[lpos++] = c;
			}
		}
	}
	if (lpos > 0) {
		line[lpos] = '\0';
		if (line[0] != '#' && ensure_track_cap(pl, pl->track_count + 1)) {
			PlaylistTrack *t = &pl->tracks[pl->track_count++];
			snprintf(t->path, sizeof(t->path), "%s", line);
			extract_basename(line, t->name, sizeof(t->name));
		}
	}
	close(fd);
}

static int compare_playlists(const void *pa, const void *pb)
{
	const Playlist *a = (const Playlist *)pa;
	const Playlist *b = (const Playlist *)pb;
	bool af = (pl_strcasecmp(a->name, "Favoritas") == 0);
	bool bf = (pl_strcasecmp(b->name, "Favoritas") == 0);
	if (af != bf)
		return af ? -1 : 1;
	return pl_strcasecmp(a->name, b->name);
}

void playlists_init(PlaylistStore *ps)
{
	memset(ps, 0, sizeof(*ps));
}

void playlists_shutdown(PlaylistStore *ps)
{
	if (!ps)
		return;
	clear_store(ps);
}

void playlists_load_drive(PlaylistStore *ps, const char *drive_root)
{
	if (!ps)
		return;
	clear_store(ps);
	ps->drive_root[0] = '\0';
	ps->dir_path[0] = '\0';

	if (!drive_root || !drive_root[0])
		return;

	snprintf(ps->drive_root, sizeof(ps->drive_root), "%s", drive_root);
	size_t rl = strlen(drive_root);
	if (rl > 0 && (drive_root[rl - 1] == '/' || drive_root[rl - 1] == '\\'))
		snprintf(ps->dir_path, sizeof(ps->dir_path), "%sWave360_Playlists", drive_root);
	else
		snprintf(ps->dir_path, sizeof(ps->dir_path), "%s/Wave360_Playlists", drive_root);

	DIR *d = opendir(ps->dir_path);
	if (!d)
		return;

	struct dirent *ent;
	while ((ent = readdir(d)) != NULL && ps->count < PLAYLIST_MAX_COUNT) {
		if (!ent->d_name[0] || ent->d_name[0] == '.')
			continue;
		if (!ends_with_ci(ent->d_name, ".m3u8") && !ends_with_ci(ent->d_name, ".m3u"))
			continue;

		Playlist *pl = &ps->lists[ps->count];
		memset(pl, 0, sizeof(*pl));
		snprintf(pl->name, sizeof(pl->name), "%s", ent->d_name);
		char *dot = strrchr(pl->name, '.');
		if (dot && dot != pl->name)
			*dot = '\0';
		snprintf(pl->file_path, sizeof(pl->file_path), "%s/%s", ps->dir_path, ent->d_name);
		load_playlist_file(pl);
		ps->count++;
	}
	closedir(d);

	if (ps->count > 1)
		qsort(ps->lists, (size_t)ps->count, sizeof(Playlist), compare_playlists);
}

int playlists_find(const PlaylistStore *ps, const char *name)
{
	if (!ps || !name || !name[0])
		return -1;
	for (int i = 0; i < ps->count; i++) {
		if (pl_strcasecmp(ps->lists[i].name, name) == 0)
			return i;
	}
	return -1;
}

void playlists_next_default_name(const PlaylistStore *ps, char *out, size_t cap)
{
	if (!out || cap < 2)
		return;
	if (!ps || playlists_find(ps, "Favoritas") < 0) {
		snprintf(out, cap, "Favoritas");
		return;
	}
	for (int n = 1; n <= 99; n++) {
		char cand[32];
		snprintf(cand, sizeof(cand), "Playlist %d", n);
		if (playlists_find(ps, cand) < 0) {
			snprintf(out, cap, "%s", cand);
			return;
		}
	}
	snprintf(out, cap, "Playlist");
}

int playlists_create(PlaylistStore *ps, const char *raw_name)
{
	if (!ps || !ps->dir_path[0] || ps->count >= PLAYLIST_MAX_COUNT)
		return -1;

	char clean[PLAYLIST_MAX_NAME];
	sanitize_playlist_name(raw_name, clean, sizeof(clean));
	if (!clean[0])
		playlists_next_default_name(ps, clean, sizeof(clean));

	int existing = playlists_find(ps, clean);
	if (existing >= 0)
		return existing;

	Playlist *pl = &ps->lists[ps->count];
	memset(pl, 0, sizeof(*pl));
	snprintf(pl->name, sizeof(pl->name), "%s", clean);
	snprintf(pl->file_path, sizeof(pl->file_path), "%s/%s.m3u8", ps->dir_path, clean);

	// Persist immediately (still succeeds in RAM even if media is read-only)
	(void)save_playlist_file(ps, pl);
	ps->count++;

	if (ps->count > 1)
		qsort(ps->lists, (size_t)ps->count, sizeof(Playlist), compare_playlists);
	return playlists_find(ps, clean);
}

int playlists_count_duplicates(const PlaylistStore *ps, int pl_idx, const char *const *paths, int count)
{
	if (!ps || pl_idx < 0 || pl_idx >= ps->count || !paths || count <= 0)
		return 0;
	const Playlist *pl = &ps->lists[pl_idx];
	int dups = 0;
	for (int k = 0; k < count; k++) {
		if (!paths[k] || !paths[k][0])
			continue;
		for (int i = 0; i < pl->track_count; i++) {
			if (strcmp(pl->tracks[i].path, paths[k]) == 0) {
				dups++;
				break;
			}
		}
	}
	return dups;
}

int playlists_add_track_opts(PlaylistStore *ps, int pl_idx, const char *track_path, bool allow_duplicates)
{
	if (!ps || pl_idx < 0 || pl_idx >= ps->count || !track_path || !track_path[0])
		return -1;
	Playlist *pl = &ps->lists[pl_idx];
	if (!allow_duplicates) {
		for (int i = 0; i < pl->track_count; i++) {
			if (strcmp(pl->tracks[i].path, track_path) == 0)
				return 0; // Already present
		}
	}
	if (!ensure_track_cap(pl, pl->track_count + 1))
		return -1;
	PlaylistTrack *t = &pl->tracks[pl->track_count++];
	snprintf(t->path, sizeof(t->path), "%s", track_path);
	extract_basename(track_path, t->name, sizeof(t->name));
	(void)save_playlist_file(ps, pl);
	return 1;
}

int playlists_add_track(PlaylistStore *ps, int pl_idx, const char *track_path)
{
	return playlists_add_track_opts(ps, pl_idx, track_path, false);
}

int playlists_add_tracks_batch_opts(PlaylistStore *ps, int pl_idx, const char *const *paths, int count, bool allow_duplicates)
{
	if (!ps || pl_idx < 0 || pl_idx >= ps->count || !paths || count <= 0)
		return 0;
	Playlist *pl = &ps->lists[pl_idx];
	int added = 0;
	for (int k = 0; k < count; k++) {
		if (!paths[k] || !paths[k][0])
			continue;
		if (!allow_duplicates) {
			bool dup = false;
			for (int i = 0; i < pl->track_count; i++) {
				if (strcmp(pl->tracks[i].path, paths[k]) == 0) {
					dup = true;
					break;
				}
			}
			if (dup)
				continue;
		}
		if (!ensure_track_cap(pl, pl->track_count + 1))
			break;
		PlaylistTrack *t = &pl->tracks[pl->track_count++];
		snprintf(t->path, sizeof(t->path), "%s", paths[k]);
		extract_basename(paths[k], t->name, sizeof(t->name));
		added++;
	}
	if (added > 0)
		(void)save_playlist_file(ps, pl);
	return added;
}

int playlists_add_tracks_batch(PlaylistStore *ps, int pl_idx, const char *const *paths, int count)
{
	return playlists_add_tracks_batch_opts(ps, pl_idx, paths, count, false);
}

bool playlists_remove_track(PlaylistStore *ps, int pl_idx, int track_idx)
{
	if (!ps || pl_idx < 0 || pl_idx >= ps->count)
		return false;
	Playlist *pl = &ps->lists[pl_idx];
	if (track_idx < 0 || track_idx >= pl->track_count)
		return false;
	if (track_idx + 1 < pl->track_count) {
		memmove(&pl->tracks[track_idx], &pl->tracks[track_idx + 1],
			(size_t)(pl->track_count - track_idx - 1) * sizeof(PlaylistTrack));
	}
	pl->track_count--;
	(void)save_playlist_file(ps, pl);
	return true;
}

bool playlists_delete(PlaylistStore *ps, int pl_idx)
{
	if (!ps || pl_idx < 0 || pl_idx >= ps->count)
		return false;
	Playlist *pl = &ps->lists[pl_idx];
	if (pl->file_path[0])
		(void)unlink(pl->file_path);
	free_playlist(pl);
	if (pl_idx + 1 < ps->count) {
		memmove(&ps->lists[pl_idx], &ps->lists[pl_idx + 1],
			(size_t)(ps->count - pl_idx - 1) * sizeof(Playlist));
	}
	ps->count--;
	return true;
}
