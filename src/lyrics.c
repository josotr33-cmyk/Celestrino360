#include "lyrics.h"
#include "cover_net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef WAVE360_HOST_TEST
#include "xsdk/kernel.h"
#include "xsdk/net.h"
#include "xsdk/thread.h"
#endif

struct LyricsStore {
	pthread_mutex_t lock;
	LyricsSnapshot snap;
	char raw_text[LYRICS_RAW_MAX];
	size_t raw_len;

	// Background online search job mailbox
	volatile int running;
	bool job_pending;
	char job_track_path[LYRICS_PATH_MAX];
	char job_title[128];
	char job_artist[128];
	char job_query[160];

#ifndef WAVE360_HOST_TEST
	HANDLE worker_thread;
	bool worker_started;
#else
	pthread_t worker_thread;
	bool worker_started;
#endif
};

// ---------------------------------------------------------------------------
// Path helpers (Xbox 360 native drive roots like "usb0:/..." or POSIX paths)
// ---------------------------------------------------------------------------
static bool extract_drive_root(const char *path, char *out, size_t cap)
{
	if (!path || !path[0] || !out || cap < 4)
		return false;
	const char *colon = strchr(path, ':');
	if (colon && colon > path) {
		size_t n = (size_t)(colon - path) + 1;
		if (path[n] == '/' || path[n] == '\\')
			n++;
		if (n + 2 < cap) {
			memcpy(out, path, n);
			if (out[n - 1] != '/' && out[n - 1] != '\\')
				out[n++] = '/';
			out[n] = '\0';
			return true;
		}
	}
	// POSIX host path fallback: use parent directory of track
	const char *slash = strrchr(path, '/');
	if (slash && slash > path) {
		size_t n = (size_t)(slash - path) + 1;
		if (n < cap) {
			memcpy(out, path, n);
			out[n] = '\0';
			return true;
		}
	}
	return false;
}

static void extract_base_stem(const char *path, char *out, size_t cap)
{
	out[0] = '\0';
	if (!path || !path[0])
		return;
	const char *base = path;
	for (const char *p = path; *p; p++) {
		if (*p == '/' || *p == '\\')
			base = p + 1;
	}
	const char *dot = strrchr(base, '.');
	size_t len = dot ? (size_t)(dot - base) : strlen(base);
	if (len >= cap)
		len = cap - 1;
	memcpy(out, base, len);
	out[len] = '\0';
}

static void sanitize_filename(const char *in, char *out, size_t cap)
{
	size_t o = 0;
	if (!in || cap == 0) {
		if (cap > 0) out[0] = '\0';
		return;
	}
	for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < cap; p++) {
		unsigned char c = *p;
		if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
		    c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
			if (o > 0 && out[o - 1] != '_')
				out[o++] = '_';
		} else {
			out[o++] = (char)c;
		}
	}
	while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.' || out[o - 1] == '_'))
		o--;
	out[o] = '\0';
}

static void build_sidecar_path(const char *track_path, const char *ext, char *out, size_t cap)
{
	out[0] = '\0';
	if (!track_path || !track_path[0])
		return;
	const char *dot = strrchr(track_path, '.');
	const char *slash = strrchr(track_path, '/');
	const char *bslash = strrchr(track_path, '\\');
	if (bslash && (!slash || bslash > slash))
		slash = bslash;
	size_t stem_len = (dot && (!slash || dot > slash)) ? (size_t)(dot - track_path) : strlen(track_path);
	if (stem_len + strlen(ext) + 1 >= cap)
		return;
	memcpy(out, track_path, stem_len);
	strcpy(out + stem_len, ext);
}

static void ensure_letras_dir(const char *drive_root, char *out_dir, size_t cap)
{
	snprintf(out_dir, cap, "%sLetras", drive_root);
	(void)mkdir(out_dir, 0777);
}

static char *read_text_file(const char *path, size_t *out_len)
{
	if (!path || !path[0])
		return NULL;
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long sz = ftell(f);
	if (sz <= 0 || sz > 256 * 1024) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	size_t cap = (size_t)sz;
	if (cap > LYRICS_RAW_MAX - 1)
		cap = LYRICS_RAW_MAX - 1;
	char *buf = (char *)malloc(cap + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t got = fread(buf, 1, cap, f);
	fclose(f);
	buf[got] = '\0';
	if (out_len)
		*out_len = got;
	return buf;
}

static bool write_text_file(const char *path, const char *data, size_t len)
{
	if (!path || !path[0] || !data || len == 0)
		return false;
	FILE *f = fopen(path, "wb");
	if (!f)
		return false;
	size_t w = fwrite(data, 1, len, f);
	fclose(f);
	return w == len;
}

// ---------------------------------------------------------------------------
// LRC & plain text parser
// ---------------------------------------------------------------------------
static bool is_netease_cjk_credit(const char *s)
{
	// Skip NetEase metadata lines like "作词 : ..." / "作曲 : ..." / "编曲 : ..."
	return (strstr(s, "\xE4\xBD\x9C\xE8\xAF\x8D") != NULL ||
	        strstr(s, "\xE4\xBD\x9C\xE6\x9B\xB2") != NULL ||
	        strstr(s, "\xE7\xBC\x96\xE6\x9B\xB2") != NULL ||
	        strstr(s, "\xE5\x88\xB6\xE4\xBD\x9C\xE4\xBA\xBA") != NULL);
}

static void trim_and_clean_line(const char *src, size_t len, char *dst, size_t cap)
{
	while (len > 0 && (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n')) {
		src++;
		len--;
	}
	while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r' || src[len - 1] == '\n'))
		len--;

	size_t o = 0;
	for (size_t i = 0; i < len && o + 1 < cap; ) {
		unsigned char c = (unsigned char)src[i];
		if (c == '\t') {
			dst[o++] = ' ';
			i++;
		} else if (c >= 0x20 && c < 0x7F) {
			dst[o++] = (char)c;
			i++;
		} else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
			// 2-byte UTF-8 (Latin-1 accents in Portuguese)
			if (o + 2 < cap) {
				dst[o++] = src[i];
				dst[o++] = src[i + 1];
			}
			i += 2;
		} else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
			// 3-byte UTF-8: keep punctuation (– — ‘ ’ “ ” • … ♪), strip CJK/symbols not in atlas
			uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
			              ((uint32_t)((unsigned char)src[i + 1] & 0x3F) << 6) |
			              (uint32_t)((unsigned char)src[i + 2] & 0x3F);
			if (cp == 0x2013 || cp == 0x2014 || cp == 0x2018 || cp == 0x2019 ||
			    cp == 0x201C || cp == 0x201D || cp == 0x2022 || cp == 0x2026 ||
			    cp == 0x266A) {
				if (o + 3 < cap) {
					dst[o++] = src[i];
					dst[o++] = src[i + 1];
					dst[o++] = src[i + 2];
				}
			} else if (cp == 0x300A || cp == 0x300B) {
				// 《 》 -> quotes
				dst[o++] = '"';
			}
			i += 3;
		} else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
			i += 4; // skip 4-byte emoji
		} else {
			i++;
		}
	}
	// Trim trailing spaces after cleanup
	while (o > 0 && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

// Parse [mm:ss], [mm:ss.xx], [mm:ss.xxx] or [mm:ss:xx] at *p; advances *p past ']' on success
static bool parse_lrc_timestamp(const char **pp, double *out_sec)
{
	const char *p = *pp;
	if (*p != '[')
		return false;
	p++;
	if (!isdigit((unsigned char)*p))
		return false;
	int mins = 0;
	while (isdigit((unsigned char)*p)) {
		mins = mins * 10 + (*p - '0');
		p++;
	}
	if (*p != ':')
		return false;
	p++;
	if (!isdigit((unsigned char)*p))
		return false;
	int secs = 0;
	while (isdigit((unsigned char)*p)) {
		secs = secs * 10 + (*p - '0');
		p++;
	}
	double frac = 0.0;
	if (*p == '.' || *p == ':') {
		p++;
		double scale = 0.1;
		while (isdigit((unsigned char)*p)) {
			frac += (*p - '0') * scale;
			scale *= 0.1;
			p++;
		}
	}
	if (*p != ']')
		return false;
	*pp = p + 1;
	*out_sec = (double)mins * 60.0 + (double)secs + frac;
	return true;
}

static int cmp_lyric_line(const void *a, const void *b)
{
	const LyricLine *la = (const LyricLine *)a;
	const LyricLine *lb = (const LyricLine *)b;
	if (la->time_sec < lb->time_sec) return -1;
	if (la->time_sec > lb->time_sec) return 1;
	return 0;
}

bool lyrics_parse_buffer(const char *raw, size_t len, LyricsSnapshot *out)
{
	if (!raw || len == 0 || !out)
		return false;

	// Skip UTF-8 BOM if present
	if (len >= 3 && (unsigned char)raw[0] == 0xEF &&
	    (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) {
		raw += 3;
		len -= 3;
	}

	out->line_count = 0;
	out->synced = false;
	out->loaded = false;

	double offset_sec = 0.0;
	int synced_count = 0;

	// First pass: collect synced LRC lines (and read [offset:...])
	const char *p = raw;
	const char *end = raw + len;
	while (p < end) {
		const char *nl = p;
		while (nl < end && *nl != '\n')
			nl++;
		size_t llen = (size_t)(nl - p);
		const char *cur = p;
		const char *lend = p + llen;
		while (cur < lend && (*cur == ' ' || *cur == '\t'))
			cur++;

		if (cur + 8 < lend && strncasecmp(cur, "[offset:", 8) == 0) {
			long ms = strtol(cur + 8, NULL, 10);
			offset_sec = (double)ms / 1000.0;
		} else {
			double times[8];
			int tcount = 0;
			const char *tp = cur;
			while (tp < lend && tcount < 8) {
				double ts = 0.0;
				const char *try_p = tp;
				if (parse_lrc_timestamp(&try_p, &ts)) {
					times[tcount++] = ts;
					tp = try_p;
				} else {
					break;
				}
			}
			if (tcount > 0) {
				char clean[LYRICS_LINE_MAX];
				// Check raw slice before stripping CJK to filter NetEase composer credits
				char raw_tmp[256];
				size_t rlen = (size_t)(lend - tp);
				if (rlen >= sizeof(raw_tmp)) rlen = sizeof(raw_tmp) - 1;
				memcpy(raw_tmp, tp, rlen);
				raw_tmp[rlen] = '\0';
				if (!is_netease_cjk_credit(raw_tmp)) {
					trim_and_clean_line(tp, (size_t)(lend - tp), clean, sizeof(clean));
					if (clean[0]) {
						for (int k = 0; k < tcount && out->line_count < LYRICS_MAX_LINES; k++) {
							double t = times[k] - offset_sec;
							if (t < 0.0) t = 0.0;
							out->lines[out->line_count].time_sec = t;
							snprintf(out->lines[out->line_count].text, LYRICS_LINE_MAX, "%s", clean);
							out->line_count++;
							synced_count++;
						}
					}
				}
			}
		}

		p = (nl < end) ? (nl + 1) : end;
	}

	if (synced_count >= 2) {
		qsort(out->lines, (size_t)out->line_count, sizeof(LyricLine), cmp_lyric_line);
		out->synced = true;
		out->loaded = true;
		return true;
	}

	// Fallback: unsynced plain text lines
	out->line_count = 0;
	p = raw;
	while (p < end && out->line_count < LYRICS_MAX_LINES) {
		const char *nl = p;
		while (nl < end && *nl != '\n')
			nl++;
		size_t llen = (size_t)(nl - p);
		const char *cur = p;
		const char *lend = p + llen;
		// Strip any leading [tag] if present
		while (cur < lend && (*cur == ' ' || *cur == '\t')) cur++;
		if (cur < lend && *cur == '[') {
			const char *rb = memchr(cur, ']', (size_t)(lend - cur));
			if (rb) cur = rb + 1;
		}
		char clean[LYRICS_LINE_MAX];
		trim_and_clean_line(cur, (size_t)(lend - cur), clean, sizeof(clean));
		if (clean[0]) {
			out->lines[out->line_count].time_sec = -1.0;
			snprintf(out->lines[out->line_count].text, LYRICS_LINE_MAX, "%s", clean);
			out->line_count++;
		}
		p = (nl < end) ? (nl + 1) : end;
	}

	out->synced = false;
	out->loaded = (out->line_count > 0);
	return out->loaded;
}

int lyrics_find_active_line(const LyricsSnapshot *snap, double position_sec, double duration_sec)
{
	if (!snap || !snap->loaded || snap->line_count <= 0)
		return -1;
	if (snap->synced) {
		// Small lead (+0.25s) so the singer sees the line right on beat
		double t = position_sec + 0.25;
		int best = 0;
		for (int i = 0; i < snap->line_count; i++) {
			if (snap->lines[i].time_sec <= t)
				best = i;
			else
				break;
		}
		return best;
	}
	// Unsynced text: estimate proportional scroll along track duration
	if (duration_sec > 1.0) {
		double frac = position_sec / duration_sec;
		if (frac < 0.0) frac = 0.0;
		if (frac > 1.0) frac = 1.0;
		int idx = (int)(frac * (double)(snap->line_count - 1));
		if (idx < 0) idx = 0;
		if (idx >= snap->line_count) idx = snap->line_count - 1;
		return idx;
	}
	return 0;
}

// ---------------------------------------------------------------------------
// Minimal plain-HTTP GET + JSON helpers for online LRC search (music.163.com)
// ---------------------------------------------------------------------------
static void url_encode_query(const char *src, char *dst, size_t cap)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)src; *p && o + 4 < cap; p++) {
		unsigned char c = *p;
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			dst[o++] = (char)c;
		} else if (c == ' ') {
			dst[o++] = '+';
		} else {
			dst[o++] = '%';
			dst[o++] = hex[c >> 4];
			dst[o++] = hex[c & 0x0F];
		}
	}
	dst[o] = '\0';
}

static bool http_get_plain(const char *host, const char *path, char **out_body, size_t *out_len)
{
	*out_body = NULL;
	*out_len = 0;

	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo *res = NULL;
	if (getaddrinfo(host, "80", &hints, &res) != 0 || !res)
		return false;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		freeaddrinfo(res);
		return false;
	}

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	int rc = connect(fd, res->ai_addr, res->ai_addrlen);
	freeaddrinfo(res);
	if (rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
		close(fd);
		return false;
	}

	struct pollfd pfd;
	pfd.fd = fd;
	pfd.events = POLLOUT;
	if (poll(&pfd, 1, 5000) <= 0) {
		close(fd);
		return false;
	}
	int so_err = 0;
	socklen_t sl = sizeof(so_err);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) {
		close(fd);
		return false;
	}

	char req[768];
	int rlen = snprintf(req, sizeof(req),
		"GET %s HTTP/1.1\r\n"
			"Host: %s\r\n"
			"User-Agent: Mozilla/5.0 (Xbox360; Celestrino360/1.6.6)\r\n"
			"Referer: http://music.163.com/\r\n"
		"Accept: application/json\r\n"
		"Accept-Encoding: identity\r\n"
		"Connection: close\r\n\r\n",
		path, host);
	if (rlen <= 0 || rlen >= (int)sizeof(req)) {
		close(fd);
		return false;
	}

	int sent = 0;
	while (sent < rlen) {
		pfd.events = POLLOUT;
		if (poll(&pfd, 1, 4000) <= 0) {
			close(fd);
			return false;
		}
		ssize_t n = send(fd, req + sent, (size_t)(rlen - sent), 0);
		if (n <= 0) {
			close(fd);
			return false;
		}
		sent += (int)n;
	}

	size_t cap = 65536;
	size_t used = 0;
	char *buf = (char *)malloc(cap);
	if (!buf) {
		close(fd);
		return false;
	}

	while (used + 1 < cap) {
		pfd.events = POLLIN;
		int pr = poll(&pfd, 1, 5000);
		if (pr <= 0)
			break;
		ssize_t n = recv(fd, buf + used, cap - 1 - used, 0);
		if (n <= 0)
			break;
		used += (size_t)n;
	}
	close(fd);
	buf[used] = '\0';

	char *hdr_end = strstr(buf, "\r\n\r\n");
	if (!hdr_end) {
		free(buf);
		return false;
	}

	// Verify HTTP 200
	if (strstr(buf, " 200 ") == NULL || strstr(buf, " 200 ") > hdr_end) {
		free(buf);
		return false;
	}

	bool chunked = false;
		for (const char *h = buf; h < hdr_end; h++) {
			if (strncasecmp(h, "transfer-encoding:", 18) == 0) {
				const char *eol = strstr(h, "\r\n");
				if (eol) {
					for (const char *q = h + 18; q + 7 <= eol; q++) {
						if (strncasecmp(q, "chunked", 7) == 0) {
							chunked = true;
							break;
						}
					}
				}
				break;
			}
		}

	char *body_start = hdr_end + 4;
	size_t raw_blen = used - (size_t)(body_start - buf);
	char *out = (char *)malloc(raw_blen + 1);
	if (!out) {
		free(buf);
		return false;
	}

	if (!chunked) {
		memcpy(out, body_start, raw_blen);
		out[raw_blen] = '\0';
		*out_body = out;
		*out_len = raw_blen;
	} else {
		// Decode HTTP/1.1 chunked encoding
		size_t o = 0;
		const char *c = body_start;
		const char *cend = body_start + raw_blen;
		while (c < cend) {
			char *next = NULL;
			unsigned long csz = strtoul(c, &next, 16);
			if (!next || next == c)
				break;
			const char *crlf = strstr(next, "\r\n");
			if (!crlf)
				break;
			c = crlf + 2;
			if (csz == 0)
				break;
			if (c + csz > cend)
				csz = (unsigned long)(cend - c);
			memcpy(out + o, c, csz);
			o += csz;
			c += csz;
			if (c + 2 <= cend && c[0] == '\r' && c[1] == '\n')
				c += 2;
		}
		out[o] = '\0';
		*out_body = out;
		*out_len = o;
	}

	free(buf);
	return *out_len > 0;
}

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static size_t append_utf8(char *dst, size_t cap, size_t o, uint32_t cp)
{
	if (cp < 0x80) {
		if (o + 1 < cap) dst[o++] = (char)cp;
	} else if (cp < 0x800) {
		if (o + 2 < cap) {
			dst[o++] = (char)(0xC0 | (cp >> 6));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp < 0x10000) {
		if (o + 3 < cap) {
			dst[o++] = (char)(0xE0 | (cp >> 12));
			dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		}
	}
	return o;
}

// Extract a JSON string value for key `"lyric":"..."` (inside `"lrc":{...}`)
static bool extract_json_lyric(const char *json, char *out, size_t cap, size_t *out_len)
{
	const char *lrc = strstr(json, "\"lrc\"");
	if (!lrc) lrc = json;
	const char *key = strstr(lrc, "\"lyric\"");
	if (!key)
		return false;
	const char *p = key + 7;
	while (*p && (*p == ' ' || *p == ':' || *p == '\t')) p++;
	if (*p != '"')
		return false;
	p++;

	size_t o = 0;
	while (*p && *p != '"' && o + 4 < cap) {
		if (*p == '\\' && p[1]) {
			p++;
			if (*p == 'n') { out[o++] = '\n'; p++; }
			else if (*p == 'r') { p++; }
			else if (*p == 't') { out[o++] = ' '; p++; }
			else if (*p == '"' || *p == '\\' || *p == '/') { out[o++] = *p++; }
			else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
				int h0 = hex_val(p[1]), h1 = hex_val(p[2]), h2 = hex_val(p[3]), h3 = hex_val(p[4]);
				if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
					uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
					o = append_utf8(out, cap, o, cp);
					p += 5;
				} else {
					p++;
				}
			} else {
				out[o++] = *p++;
			}
		} else {
			out[o++] = *p++;
		}
	}
	out[o] = '\0';
	if (out_len) *out_len = o;
	return o > 8;
}

// Extract up to max_ids song IDs from `"songs":[{"id":12345,...}, ...]`
static int extract_netease_song_ids(const char *json, unsigned long *ids, int max_ids)
{
	const char *songs = strstr(json, "\"songs\"");
	if (!songs)
		return 0;
	int count = 0;
	const char *p = songs;
	// Song objects appear with `"id":<num>,"name":`
	while (count < max_ids && (p = strstr(p, "\"id\":")) != NULL) {
		p += 5;
		while (*p == ' ') p++;
		char *endp = NULL;
		unsigned long id = strtoul(p, &endp, 10);
		if (endp && endp > p && id > 1000) {
			// Verify this is a song object (followed closely by "name":)
			const char *chk = endp;
			if (strncmp(chk, ",\"name\":", 8) == 0) {
				bool dup = false;
				for (int j = 0; j < count; j++) {
					if (ids[j] == id) { dup = true; break; }
				}
				if (!dup)
					ids[count++] = id;
			}
		}
	}
	return count;
}

static bool fetch_online_lrc(const char *query, char *out_lrc, size_t out_cap, size_t *out_len)
{
	if (!query || !query[0])
		return false;

	char enc[256];
	url_encode_query(query, enc, sizeof(enc));

	char path[384];
	snprintf(path, sizeof(path), "/api/search/get?s=%s&type=1&limit=5", enc);

	char *search_json = NULL;
	size_t search_len = 0;
	if (!http_get_plain("music.163.com", path, &search_json, &search_len))
		return false;

	unsigned long ids[5];
	int n_ids = extract_netease_song_ids(search_json, ids, 5);
	free(search_json);

	if (n_ids <= 0)
		return false;

	// Try each candidate ID until we find real synced LRC lyrics
	char fallback_txt[LYRICS_RAW_MAX];
	size_t fallback_len = 0;
	fallback_txt[0] = '\0';

	for (int i = 0; i < n_ids; i++) {
		char lpath[128];
		snprintf(lpath, sizeof(lpath), "/api/song/lyric?id=%lu&lv=1", ids[i]);
		char *ljson = NULL;
		size_t llen = 0;
		if (!http_get_plain("music.163.com", lpath, &ljson, &llen))
			continue;

		char tmp[LYRICS_RAW_MAX];
		size_t tlen = 0;
		bool got = extract_json_lyric(ljson, tmp, sizeof(tmp), &tlen);
		free(ljson);
		if (!got || tlen < 16)
			continue;

		LyricsSnapshot probe;
		memset(&probe, 0, sizeof(probe));
		if (lyrics_parse_buffer(tmp, tlen, &probe)) {
			if (probe.synced && probe.line_count >= 4) {
				size_t copy = tlen < out_cap - 1 ? tlen : out_cap - 1;
				memcpy(out_lrc, tmp, copy);
				out_lrc[copy] = '\0';
				if (out_len) *out_len = copy;
				return true;
			}
			if (fallback_len == 0 && probe.line_count >= 3) {
				size_t copy = tlen < sizeof(fallback_txt) - 1 ? tlen : sizeof(fallback_txt) - 1;
				memcpy(fallback_txt, tmp, copy);
				fallback_txt[copy] = '\0';
				fallback_len = copy;
			}
		}
	}

	if (fallback_len > 0) {
		size_t copy = fallback_len < out_cap - 1 ? fallback_len : out_cap - 1;
		memcpy(out_lrc, fallback_txt, copy);
		out_lrc[copy] = '\0';
		if (out_len) *out_len = copy;
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// Background worker thread
// ---------------------------------------------------------------------------
static void lyrics_worker_loop(LyricsStore *ls)
{
	while (ls->running) {
		bool has_job = false;
		char track_path[LYRICS_PATH_MAX];
		char title[128];
		char artist[128];
		char query[160];

		pthread_mutex_lock(&ls->lock);
		if (ls->job_pending) {
			has_job = true;
			ls->job_pending = false;
			ls->snap.fetching = true;
			snprintf(track_path, sizeof(track_path), "%s", ls->job_track_path);
			snprintf(title, sizeof(title), "%s", ls->job_title);
			snprintf(artist, sizeof(artist), "%s", ls->job_artist);
			snprintf(query, sizeof(query), "%s", ls->job_query);
			snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
				"Buscando letra online: %s...", query);
		}
		pthread_mutex_unlock(&ls->lock);

		if (!has_job) {
#ifndef WAVE360_HOST_TEST
			xsdk_thread_sleep(50);
#else
			usleep(50000);
#endif
			continue;
		}

		bool net_ok = true;
	#ifndef WAVE360_HOST_TEST
			uint32_t link = 0;
			struct in_addr ip_addr;
			ip_addr.s_addr = 0;
			net_ok = (xsdk_net_link(&link) == 0 && (link & XSDK_NET_LINK_ACTIVE) != 0 &&
			          xsdk_net_address(&ip_addr) == 0 && ip_addr.s_addr != 0);
	#endif

		if (!net_ok) {
			pthread_mutex_lock(&ls->lock);
			ls->snap.fetching = false;
			snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
				"Sem internet no Xbox · Envie a letra pelo celular!");
			pthread_mutex_unlock(&ls->lock);
			continue;
		}

		char *lrc_buf = (char *)malloc(LYRICS_RAW_MAX);
		size_t lrc_len = 0;
		bool found = false;
		if (lrc_buf) {
			found = fetch_online_lrc(query, lrc_buf, LYRICS_RAW_MAX, &lrc_len);
		}

		if (found && lrc_len > 0) {
			char saved[LYRICS_PATH_MAX] = { 0 };
			// Only overwrite UI if user hasn't switched to a different track while downloading
			pthread_mutex_lock(&ls->lock);
			bool still_same = (!track_path[0] || strcmp(ls->snap.track_path, track_path) == 0);
			pthread_mutex_unlock(&ls->lock);

			if (still_same) {
				lyrics_set_raw_text(ls, track_path, title, artist,
					lrc_buf, lrc_len, "Online (salva no USB)", true,
					saved, sizeof(saved));
			}
			pthread_mutex_lock(&ls->lock);
			ls->snap.fetching = false;
			pthread_mutex_unlock(&ls->lock);
		} else {
			pthread_mutex_lock(&ls->lock);
			ls->snap.fetching = false;
			if (!ls->snap.loaded) {
				snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
					"Letra não encontrada · Busque no celular (LRCLIB) ou cole!");
			}
			pthread_mutex_unlock(&ls->lock);
		}
		free(lrc_buf);
	}
}

#ifndef WAVE360_HOST_TEST
static uint32_t lyrics_thread_entry(void *ctx)
{
	lyrics_worker_loop((LyricsStore *)ctx);
	return 0;
}
#else
static void *lyrics_thread_entry(void *ctx)
{
	lyrics_worker_loop((LyricsStore *)ctx);
	return NULL;
}
#endif

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
LyricsStore *lyrics_create(void)
{
	LyricsStore *ls = (LyricsStore *)calloc(1, sizeof(LyricsStore));
	if (!ls)
		return NULL;
	pthread_mutex_init(&ls->lock, NULL);
	ls->running = 1;
	snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
		"Toque uma música para carregar a letra");

#ifndef WAVE360_HOST_TEST
	NTSTATUS st = xsdk_thread_create_on(&ls->worker_thread, 128 * 1024, lyrics_thread_entry, ls, 3);
	ls->worker_started = NT_SUCCESS(st);
#else
	ls->worker_started = (pthread_create(&ls->worker_thread, NULL, lyrics_thread_entry, ls) == 0);
#endif
	return ls;
}

void lyrics_destroy(LyricsStore *ls)
{
	if (!ls)
		return;
	ls->running = 0;
	if (ls->worker_started) {
	#ifndef WAVE360_HOST_TEST
			NtWaitForSingleObjectEx(ls->worker_thread, 0, 0, NULL);
			NtClose(ls->worker_thread);
			ls->worker_thread = 0;
	#else
			pthread_join(ls->worker_thread, NULL);
	#endif
		ls->worker_started = false;
	}
	pthread_mutex_destroy(&ls->lock);
	free(ls);
}

static bool try_load_file(LyricsStore *ls, const char *file_path, const char *track_path, const char *src_label)
{
	size_t flen = 0;
	char *buf = read_text_file(file_path, &flen);
	if (!buf)
		return false;

	LyricsSnapshot parsed;
	memset(&parsed, 0, sizeof(parsed));
	bool ok = lyrics_parse_buffer(buf, flen, &parsed);
	if (ok) {
		pthread_mutex_lock(&ls->lock);
		uint32_t gen = ls->snap.generation + 1;
		ls->snap = parsed;
		ls->snap.generation = gen;
		ls->snap.fetching = false;
		snprintf(ls->snap.track_path, sizeof(ls->snap.track_path), "%s", track_path ? track_path : "");
		snprintf(ls->snap.file_path, sizeof(ls->snap.file_path), "%s", file_path);
		snprintf(ls->snap.source, sizeof(ls->snap.source), "%s", src_label);
		snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
			"%s · %d linhas (%s)", src_label, parsed.line_count,
			parsed.synced ? "sincronizada" : "texto");
		size_t copy = flen < LYRICS_RAW_MAX - 1 ? flen : LYRICS_RAW_MAX - 1;
		memcpy(ls->raw_text, buf, copy);
		ls->raw_text[copy] = '\0';
		ls->raw_len = copy;
		pthread_mutex_unlock(&ls->lock);
	}
	free(buf);
	return ok;
}

bool lyrics_load_for_track(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist, const char *album,
	bool auto_online)
{
	if (!ls)
		return false;

	// Build candidate local paths
	char cand[8][LYRICS_PATH_MAX];
	const char *labels[8];
	int nc = 0;

	bool is_local = (track_path && track_path[0] &&
	                 strncmp(track_path, "http://", 7) != 0 &&
	                 strncmp(track_path, "wifi-", 5) != 0 &&
	                 strncmp(track_path, "mem://", 6) != 0);

	if (is_local) {
		build_sidecar_path(track_path, ".lrc", cand[nc], sizeof(cand[nc]));
		if (cand[nc][0]) { labels[nc++] = "USB (.lrc)"; }
		build_sidecar_path(track_path, ".txt", cand[nc], sizeof(cand[nc]));
		if (cand[nc][0]) { labels[nc++] = "USB (.txt)"; }

		char root[64];
		if (extract_drive_root(track_path, root, sizeof(root))) {
			char stem[160];
			extract_base_stem(track_path, stem, sizeof(stem));
			if (stem[0]) {
				snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.lrc", root, stem);
				labels[nc++] = "/Letras (.lrc)";
				snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.txt", root, stem);
				labels[nc++] = "/Letras (.txt)";
			}
			if (title && title[0] && artist && artist[0]) {
				char clean[160], raw_n[180];
				snprintf(raw_n, sizeof(raw_n), "%s - %s", artist, title);
				sanitize_filename(raw_n, clean, sizeof(clean));
				if (clean[0] && nc + 2 <= 8) {
					snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.lrc", root, clean);
					labels[nc++] = "/Letras (.lrc)";
					snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.txt", root, clean);
					labels[nc++] = "/Letras (.txt)";
				}
			}
			if (title && title[0] && nc + 2 <= 8) {
				char clean[160];
				sanitize_filename(title, clean, sizeof(clean));
				if (clean[0]) {
					snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.lrc", root, clean);
					labels[nc++] = "/Letras (.lrc)";
					snprintf(cand[nc], sizeof(cand[nc]), "%sLetras/%s.txt", root, clean);
					labels[nc++] = "/Letras (.txt)";
				}
			}
		}
	}

	for (int i = 0; i < nc; i++) {
		if (try_load_file(ls, cand[i], track_path, labels[i]))
			return true;
	}

	// No local lyrics found: clear current snapshot and optionally trigger online search
	pthread_mutex_lock(&ls->lock);
	uint32_t gen = ls->snap.generation + 1;
	memset(&ls->snap, 0, sizeof(ls->snap));
	ls->snap.generation = gen;
	snprintf(ls->snap.track_path, sizeof(ls->snap.track_path), "%s", track_path ? track_path : "");
	ls->raw_text[0] = '\0';
	ls->raw_len = 0;
	snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
		auto_online ? "Buscando letra sincronizada online..."
		            : "Sem letra local · Aperte Y ou use o celular (aba Karaokê)");
	pthread_mutex_unlock(&ls->lock);

	if (auto_online) {
		char q[160] = { 0 };
		cover_net_build_query(title, artist, album, track_path, q, sizeof(q));
		if (q[0])
			lyrics_request_online_search(ls, track_path, title, artist, q);
	}
	return false;
}

void lyrics_request_online_search(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist, const char *custom_query)
{
	if (!ls)
		return;
	char q[160] = { 0 };
	if (custom_query && custom_query[0]) {
		snprintf(q, sizeof(q), "%s", custom_query);
	} else {
		cover_net_build_query(title, artist, NULL, track_path, q, sizeof(q));
	}
	if (!q[0])
		return;

	pthread_mutex_lock(&ls->lock);
	snprintf(ls->job_track_path, sizeof(ls->job_track_path), "%s", track_path ? track_path : "");
	snprintf(ls->job_title, sizeof(ls->job_title), "%s", title ? title : "");
	snprintf(ls->job_artist, sizeof(ls->job_artist), "%s", artist ? artist : "");
	snprintf(ls->job_query, sizeof(ls->job_query), "%s", q);
	ls->job_pending = true;
	ls->snap.fetching = true;
	snprintf(ls->snap.status_text, sizeof(ls->snap.status_text), "Buscando letra online: %s...", q);
	pthread_mutex_unlock(&ls->lock);
}

bool lyrics_set_raw_text(
	LyricsStore *ls, const char *track_path,
	const char *title, const char *artist,
	const char *raw_text, size_t raw_len,
	const char *source_label, bool save_to_disk,
	char *out_saved_path, size_t out_saved_cap)
{
	if (out_saved_path && out_saved_cap > 0)
		out_saved_path[0] = '\0';
	if (!ls || !raw_text || raw_len == 0)
		return false;

	LyricsSnapshot parsed;
	memset(&parsed, 0, sizeof(parsed));
	if (!lyrics_parse_buffer(raw_text, raw_len, &parsed))
		return false;

	char saved_path[LYRICS_PATH_MAX] = { 0 };
	if (save_to_disk && track_path && track_path[0]) {
		char root[64];
		if (extract_drive_root(track_path, root, sizeof(root))) {
			char ldir[128];
			ensure_letras_dir(root, ldir, sizeof(ldir));
			char stem[160];
			extract_base_stem(track_path, stem, sizeof(stem));
			if (!stem[0] && title && title[0])
				sanitize_filename(title, stem, sizeof(stem));
			if (!stem[0])
				snprintf(stem, sizeof(stem), "letra_atual");
			const char *ext = parsed.synced ? ".lrc" : ".txt";
			snprintf(saved_path, sizeof(saved_path), "%s/%s%s", ldir, stem, ext);
			if (!write_text_file(saved_path, raw_text, raw_len))
				saved_path[0] = '\0';
		}
	}

	pthread_mutex_lock(&ls->lock);
	uint32_t gen = ls->snap.generation + 1;
	ls->snap = parsed;
	ls->snap.generation = gen;
	ls->snap.fetching = false;
	snprintf(ls->snap.track_path, sizeof(ls->snap.track_path), "%s", track_path ? track_path : "");
	snprintf(ls->snap.file_path, sizeof(ls->snap.file_path), "%s", saved_path);
	const char *lbl = (source_label && source_label[0]) ? source_label : "Celular";
	snprintf(ls->snap.source, sizeof(ls->snap.source), "%s", lbl);
	snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
		"%s · %d linhas (%s)", lbl, parsed.line_count,
		parsed.synced ? "sincronizada" : "texto");

	size_t copy = raw_len < LYRICS_RAW_MAX - 1 ? raw_len : LYRICS_RAW_MAX - 1;
	memcpy(ls->raw_text, raw_text, copy);
	ls->raw_text[copy] = '\0';
	ls->raw_len = copy;
	pthread_mutex_unlock(&ls->lock);

	if (out_saved_path && out_saved_cap > 0 && saved_path[0])
		snprintf(out_saved_path, out_saved_cap, "%s", saved_path);
	return true;
}

void lyrics_clear(LyricsStore *ls)
{
	if (!ls)
		return;
	pthread_mutex_lock(&ls->lock);
	uint32_t gen = ls->snap.generation + 1;
	memset(&ls->snap, 0, sizeof(ls->snap));
	ls->snap.generation = gen;
	ls->raw_text[0] = '\0';
	ls->raw_len = 0;
	snprintf(ls->snap.status_text, sizeof(ls->snap.status_text),
		"Toque uma música para carregar a letra");
	pthread_mutex_unlock(&ls->lock);
}

void lyrics_get_snapshot(LyricsStore *ls, LyricsSnapshot *out)
{
	if (!ls || !out)
		return;
	pthread_mutex_lock(&ls->lock);
	*out = ls->snap;
	pthread_mutex_unlock(&ls->lock);
}

size_t lyrics_get_raw_text(LyricsStore *ls, char *out, size_t cap)
{
	if (!ls || !out || cap == 0)
		return 0;
	pthread_mutex_lock(&ls->lock);
	size_t n = ls->raw_len < cap - 1 ? ls->raw_len : cap - 1;
	if (n > 0)
		memcpy(out, ls->raw_text, n);
	out[n] = '\0';
	pthread_mutex_unlock(&ls->lock);
	return n;
}
