#include "cover_net.h"
#include "metadata.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef WAVE360_HOST_TEST
#include "xsdk/kernel.h"
#include "xsdk/net.h"
#include "xsdk/thread.h"
#endif

enum {
	HTTP_MAX_JSON_BYTES = 160 * 1024,
	HTTP_MAX_IMG_BYTES = 2 * 1024 * 1024,
	HTTP_TIMEOUT_SEC = 8,
	HTTP_MAX_REDIRECTS = 3,
	DNS_CACHE_SLOTS = 6,
};

typedef enum {
	JOB_NONE = 0,
	JOB_SEARCH = 1,
	JOB_DOWNLOAD = 2,
	JOB_AUTO = 3,
} PendingJobKind;

typedef struct {
	char host[96];
	uint32_t addr_be;
	bool valid;
} DnsCacheEntry;

struct CoverNet {
	volatile int running;
	pthread_mutex_t lock;

	// Pending manual job (takes priority over auto job)
	PendingJobKind manual_job;
	char manual_query[COVER_NET_QUERY_MAX];
	CoverNetResult manual_item;
	char manual_track_path[COVER_NET_PATH_MAX];
	bool manual_whole_folder;

	// Pending silent auto-fetch job
	bool auto_pending;
	char auto_track_path[COVER_NET_PATH_MAX];
	char auto_query[COVER_NET_QUERY_MAX];
	char auto_alt_query[COVER_NET_QUERY_MAX];

	CoverNetSnapshot snap;
	DnsCacheEntry dns_cache[DNS_CACHE_SLOTS];

#ifndef WAVE360_HOST_TEST
	HANDLE thread_handle;
#else
	pthread_t thread_handle;
	bool thread_started;
#endif
};

static void sleep_ms(int ms)
{
#ifndef WAVE360_HOST_TEST
	xsdk_thread_sleep((uint32_t)ms);
#else
	usleep((useconds_t)ms * 1000u);
#endif
}

static bool has_network_link(void)
{
#ifndef WAVE360_HOST_TEST
	uint32_t link = 0;
	if (xsdk_net_link(&link) != 0 || (link & XSDK_NET_LINK_ACTIVE) == 0)
		return false;
	struct in_addr addr;
	addr.s_addr = 0;
	if (xsdk_net_address(&addr) != 0 || addr.s_addr == 0)
		return false;
	return true;
#else
	return true;
#endif
}

static bool is_unknown_tag(const char *s)
{
	if (!s || !s[0])
		return true;
	if (strcasecmp(s, "Artista Desconhecido") == 0 ||
	    strcasecmp(s, "Desconhecido") == 0 ||
	    strcasecmp(s, "Unknown Artist") == 0 ||
	    strcasecmp(s, "Unknown") == 0 ||
	    strcasecmp(s, "Outros") == 0 ||
	    strcasecmp(s, "Various Artists") == 0)
		return true;
	return false;
}

static void strip_bracket_noise(char *s)
{
	// Remove parenthetical or bracketed download noise like "(Official Video)", "[Clipe Oficial]", "(Ao Vivo)"
	static const char *const noise_words[] = {
		"official", "oficial", "video", "clipe", "audio", "lyric", "letra",
		"hd", "4k", "hq", "320kbps", "128kbps", "mp3", "flac", "wav",
		"download", "www.", ".com", ".net", ".br", "suamusica", "palcomp3",
		"visualizer", "videoclipe", "dvd", "ao vivo", "live", "remix",
	};

	char *p = s;
	while (*p) {
		if (*p == '(' || *p == '[') {
			char close = (*p == '(') ? ')' : ']';
			char *end = strchr(p + 1, close);
			if (end) {
				// Lowercase copy of content inside brackets
				char inner[128];
				size_t len = (size_t)(end - (p + 1));
				if (len >= sizeof(inner)) len = sizeof(inner) - 1;
				for (size_t i = 0; i < len; i++)
					inner[i] = (char)tolower((unsigned char)p[1 + i]);
				inner[len] = '\0';

				bool remove = false;
				for (size_t k = 0; k < sizeof(noise_words) / sizeof(noise_words[0]); k++) {
					if (strstr(inner, noise_words[k]) != NULL) {
						remove = true;
						break;
					}
				}
				if (remove) {
					memmove(p, end + 1, strlen(end + 1) + 1);
					continue;
				}
			}
		}
		p++;
	}
}

static void clean_music_text(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	dst[0] = '\0';
	if (!src || !src[0])
		return;

	char buf[256];
	snprintf(buf, sizeof(buf), "%s", src);

	// Strip file extension if present
	char *dot = strrchr(buf, '.');
	if (dot && strlen(dot) <= 5) {
		if (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".flac") == 0 ||
		    strcasecmp(dot, ".wav") == 0 || strcasecmp(dot, ".ogg") == 0 ||
		    strcasecmp(dot, ".m4a") == 0) {
			*dot = '\0';
		}
	}

	// Replace underscores and tabs with spaces
	for (char *p = buf; *p; p++) {
		if (*p == '_' || *p == '\t')
			*p = ' ';
	}

	// Strip leading track numbers: "01 - ", "02. ", "12) ", "01 "
	char *start = buf;
	while (*start == ' ')
		start++;
	if (isdigit((unsigned char)start[0])) {
		char *q = start;
		int digits = 0;
		while (isdigit((unsigned char)*q) && digits < 3) {
			q++;
			digits++;
		}
		if (digits > 0 && (*q == '.' || *q == ')' || *q == '-' || *q == ' ')) {
			while (*q == '.' || *q == ')' || *q == '-' || *q == ' ')
				q++;
			if (*q)
				start = q;
		}
	}

	strip_bracket_noise(start);

	// Strip trailing "feat." / "ft." / "part." that often confuses exact search
	char *p = start;
	while (*p) {
		if ((strncasecmp(p, " feat.", 6) == 0) || (strncasecmp(p, " feat ", 6) == 0) ||
		    (strncasecmp(p, " ft.", 4) == 0) || (strncasecmp(p, " ft ", 4) == 0) ||
		    (strncasecmp(p, " part.", 6) == 0) || (strncasecmp(p, " part ", 6) == 0)) {
			*p = '\0';
			break;
		}
		p++;
	}

	// Collapse whitespace and trim
	size_t o = 0;
	bool prev_sp = true;
	for (char *q = start; *q && o + 1 < cap; q++) {
		unsigned char ch = (unsigned char)*q;
		if (ch < 0x20 || ch == ' ') {
			if (!prev_sp) {
				dst[o++] = ' ';
				prev_sp = true;
			}
		} else {
			dst[o++] = (char)ch;
			prev_sp = false;
		}
	}
	while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '-'))
		o--;
	dst[o] = '\0';
}

static bool strcasestr_simple(const char *hay, const char *needle)
{
	if (!hay || !needle || !needle[0])
		return false;
	size_t nl = strlen(needle);
	for (const char *p = hay; *p; p++) {
		if (strncasecmp(p, needle, nl) == 0)
			return true;
	}
	return false;
}

void cover_net_build_query(
	const char *title, const char *artist, const char *album, const char *path,
	char *out_query, size_t out_cap)
{
	if (!out_query || out_cap == 0)
		return;
	out_query[0] = '\0';

	char clean_title[128] = {0};
	char clean_artist[128] = {0};
	char clean_album[128] = {0};

	if (title && title[0]) {
		clean_music_text(title, clean_title, sizeof(clean_title));
	} else if (path && path[0]) {
		const char *base = strrchr(path, '/');
		const char *bsl = strrchr(path, '\\');
		if (bsl && (!base || bsl > base)) base = bsl;
		base = base ? (base + 1) : path;
		clean_music_text(base, clean_title, sizeof(clean_title));
	}

	if (artist && !is_unknown_tag(artist))
		clean_music_text(artist, clean_artist, sizeof(clean_artist));
	if (album && !is_unknown_tag(album))
		clean_music_text(album, clean_album, sizeof(clean_album));

	if (clean_artist[0] && clean_title[0]) {
		if (strcasestr_simple(clean_title, clean_artist))
			snprintf(out_query, out_cap, "%s", clean_title);
		else
			snprintf(out_query, out_cap, "%s %s", clean_artist, clean_title);
	} else if (clean_title[0]) {
		snprintf(out_query, out_cap, "%s", clean_title);
	} else if (clean_artist[0] && clean_album[0]) {
		snprintf(out_query, out_cap, "%s %s", clean_artist, clean_album);
	} else if (clean_artist[0]) {
		snprintf(out_query, out_cap, "%s", clean_artist);
	}
}

static void url_encode(const char *src, char *dst, size_t cap)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)src; *p && o + 4 < cap; p++) {
		unsigned char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
			dst[o++] = (char)c;
		} else if (c == ' ') {
			dst[o++] = '%';
			dst[o++] = '2';
			dst[o++] = '0';
		} else {
			dst[o++] = '%';
			dst[o++] = hex[c >> 4];
			dst[o++] = hex[c & 0x0F];
		}
	}
	dst[o] = '\0';
}

static bool resolve_host_cached(CoverNet *cn, const char *host, uint32_t *out_addr_be)
{
	if (!host || !host[0] || !out_addr_be)
		return false;

	// Check numeric IP first
	struct in_addr num;
	if (inet_pton(AF_INET, host, &num) == 1) {
		*out_addr_be = num.s_addr;
		return true;
	}

	// Check cache
	if (cn) {
		for (int i = 0; i < DNS_CACHE_SLOTS; i++) {
			if (cn->dns_cache[i].valid && strcasecmp(cn->dns_cache[i].host, host) == 0) {
				*out_addr_be = cn->dns_cache[i].addr_be;
				return true;
			}
		}
	}

	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;

	struct addrinfo *res = NULL;
	// Note: xsdk getaddrinfo requires numeric service string ("80")
	int rc = getaddrinfo(host, "80", &hints, &res);
	if (rc != 0 || !res)
		return false;

	uint32_t addr_be = ((const struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
	freeaddrinfo(res);

	if (addr_be == 0)
		return false;

	if (cn) {
		int slot = 0;
		for (int i = 0; i < DNS_CACHE_SLOTS; i++) {
			if (!cn->dns_cache[i].valid) {
				slot = i;
				break;
			}
		}
		snprintf(cn->dns_cache[slot].host, sizeof(cn->dns_cache[slot].host), "%s", host);
		cn->dns_cache[slot].addr_be = addr_be;
		cn->dns_cache[slot].valid = true;
	}

	*out_addr_be = addr_be;
	return true;
}

static bool parse_http_url(const char *url, char *host, size_t host_cap, uint16_t *out_port, char *path, size_t path_cap)
{
	if (!url || !host || !path || !out_port)
		return false;

	const char *p = url;
	if (strncasecmp(p, "http://", 7) == 0) {
		p += 7;
	} else if (strncasecmp(p, "https://", 8) == 0) {
		// Downgrade to plain HTTP port 80 (Deezer API & CDN both support plain HTTP!)
		p += 8;
	} else {
		return false;
	}

	const char *slash = strchr(p, '/');
	const char *host_end = slash ? slash : (p + strlen(p));
	const char *colon = NULL;
	for (const char *q = p; q < host_end; q++) {
		if (*q == ':') {
			colon = q;
			break;
		}
	}

	size_t hlen = (size_t)((colon ? colon : host_end) - p);
	if (hlen == 0 || hlen >= host_cap)
		return false;
	memcpy(host, p, hlen);
	host[hlen] = '\0';

	uint16_t port = 80;
	if (colon && colon + 1 < host_end) {
		long pv = strtol(colon + 1, NULL, 10);
		if (pv > 0 && pv <= 65535 && pv != 443)
			port = (uint16_t)pv;
	}
	*out_port = port;

	if (slash)
		snprintf(path, path_cap, "%s", slash);
	else
		snprintf(path, path_cap, "/");
	return true;
}

static bool decode_chunked_body(uint8_t *buf, size_t *io_len)
{
	size_t in_len = *io_len;
	size_t r = 0, w = 0;
	while (r < in_len) {
		// Parse hex chunk size line
		size_t chunk_sz = 0;
		bool any_hex = false;
		while (r < in_len) {
			unsigned char c = buf[r];
			if (c >= '0' && c <= '9') {
				chunk_sz = (chunk_sz << 4) | (size_t)(c - '0');
				any_hex = true;
				r++;
			} else if (c >= 'a' && c <= 'f') {
				chunk_sz = (chunk_sz << 4) | (size_t)(c - 'a' + 10);
				any_hex = true;
				r++;
			} else if (c >= 'A' && c <= 'F') {
				chunk_sz = (chunk_sz << 4) | (size_t)(c - 'A' + 10);
				any_hex = true;
				r++;
			} else {
				break;
			}
		}
		if (!any_hex)
			break;
		// Skip chunk extension + CRLF
		while (r < in_len && buf[r] != '\n')
			r++;
		if (r < in_len && buf[r] == '\n')
			r++;

		if (chunk_sz == 0)
			break;
		if (r + chunk_sz > in_len)
			chunk_sz = in_len - r;
		memmove(buf + w, buf + r, chunk_sz);
		w += chunk_sz;
		r += chunk_sz;

		// Skip trailing CRLF after chunk payload
		if (r < in_len && buf[r] == '\r') r++;
		if (r < in_len && buf[r] == '\n') r++;
	}
	*io_len = w;
	return w > 0;
}

static bool http_get_once(
	CoverNet *cn, const char *url, size_t max_bytes,
	uint8_t **out_body, size_t *out_len, int *out_status,
	char *out_redirect, size_t redirect_cap)
{
	*out_body = NULL;
	*out_len = 0;
	if (out_status) *out_status = 0;
	if (out_redirect && redirect_cap > 0) out_redirect[0] = '\0';

	char host[96], path[384];
	uint16_t port = 80;
	if (!parse_http_url(url, host, sizeof(host), &port, path, sizeof(path)))
		return false;

	uint32_t addr_be = 0;
	if (!resolve_host_cached(cn, host, &addr_be))
		return false;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	struct timeval tv;
	tv.tv_sec = HTTP_TIMEOUT_SEC;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = addr_be;

	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return false;
	}

	char req[768];
	int req_len = snprintf(req, sizeof(req),
		"GET %s HTTP/1.1\r\n"
		"Host: %s\r\n"
		"User-Agent: Celestrino360/1.4 (Xbox360)\r\n"
		"Accept: */*\r\n"
		"Accept-Encoding: identity\r\n"
		"Connection: close\r\n\r\n",
		path, host);
	if (req_len <= 0 || (size_t)req_len >= sizeof(req)) {
		close(fd);
		return false;
	}

	size_t sent = 0;
	while (sent < (size_t)req_len) {
		ssize_t n = send(fd, req + sent, (size_t)req_len - sent, 0);
		if (n > 0) {
			sent += (size_t)n;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			close(fd);
			return false;
		}
	}

	// Read response into growing buffer (capped at max_bytes + 8 KB headers)
	size_t cap = 16384;
	size_t hard_cap = max_bytes + 8192;
	uint8_t *raw = (uint8_t *)malloc(cap);
	if (!raw) {
		close(fd);
		return false;
	}

	size_t total = 0;
	while (total < hard_cap) {
		if (cn && !cn->running)
			break;
		if (total + 8192 > cap) {
			size_t ncap = cap * 2;
			if (ncap > hard_cap) ncap = hard_cap;
			if (ncap <= cap) break;
			uint8_t *nb = (uint8_t *)realloc(raw, ncap);
			if (!nb) break;
			raw = nb;
			cap = ncap;
		}
		ssize_t n = recv(fd, raw + total, cap - total, 0);
		if (n > 0) {
			total += (size_t)n;
		} else if (n == 0) {
			break;
		} else if (errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	close(fd);

	if (total < 16) {
		free(raw);
		return false;
	}

	// Find end of HTTP headers ("\r\n\r\n")
	size_t hdr_end = 0;
	for (size_t i = 0; i + 4 <= total; i++) {
		if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
			hdr_end = i + 4;
			break;
		}
	}
	if (hdr_end == 0) {
		free(raw);
		return false;
	}

	// Parse HTTP status code
	int status = 0;
	char *sp = (char *)memchr(raw, ' ', hdr_end);
	if (sp && (size_t)(sp - (char *)raw) + 4 <= hdr_end)
		status = atoi(sp + 1);
	if (out_status)
		*out_status = status;

	// Check Transfer-Encoding: chunked and Location: header
	bool is_chunked = false;
	size_t line_start = 0;
	for (size_t i = 0; i + 1 < hdr_end; i++) {
		if (raw[i] == '\r' && raw[i + 1] == '\n') {
			size_t line_len = i - line_start;
			const char *line = (const char *)(raw + line_start);
			if (line_len > 18 && strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
				for (size_t k = 18; k + 7 <= line_len; k++) {
					if (strncasecmp(line + k, "chunked", 7) == 0) {
						is_chunked = true;
						break;
					}
				}
			} else if (out_redirect && redirect_cap > 0 && line_len > 9 && strncasecmp(line, "Location:", 9) == 0) {
				size_t k = 9;
				while (k < line_len && (line[k] == ' ' || line[k] == '\t'))
					k++;
				size_t vlen = line_len - k;
				if (vlen >= redirect_cap) vlen = redirect_cap - 1;
				memcpy(out_redirect, line + k, vlen);
				out_redirect[vlen] = '\0';
			}
			line_start = i + 2;
		}
	}

	if (status >= 300 && status < 400 && out_redirect && out_redirect[0]) {
		free(raw);
		return false;
	}
	if (status < 200 || status >= 300) {
		free(raw);
		return false;
	}

	size_t body_len = total - hdr_end;
	if (body_len == 0) {
		free(raw);
		return false;
	}
	memmove(raw, raw + hdr_end, body_len);
	if (is_chunked) {
		if (!decode_chunked_body(raw, &body_len)) {
			free(raw);
			return false;
		}
	}

	// Add NUL terminator safely for JSON callers
	if (body_len < cap)
		raw[body_len] = '\0';
	else {
		uint8_t *nb = (uint8_t *)realloc(raw, body_len + 1);
		if (nb) {
			raw = nb;
			raw[body_len] = '\0';
		}
	}

	*out_body = raw;
	*out_len = body_len;
	return true;
}

static bool http_get(CoverNet *cn, const char *url, size_t max_bytes, uint8_t **out_body, size_t *out_len)
{
	char cur_url[384];
	snprintf(cur_url, sizeof(cur_url), "%s", url);

	for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
		int status = 0;
		char next_url[384] = {0};
		if (http_get_once(cn, cur_url, max_bytes, out_body, out_len, &status, next_url, sizeof(next_url)))
			return true;
		if (status >= 300 && status < 400 && next_url[0]) {
			snprintf(cur_url, sizeof(cur_url), "%s", next_url);
			continue;
		}
		break;
	}
	return false;
}

// ---------------------------------------------------------------------------
// Minimal, Zero-Dependency JSON String Extractor (handles UTF-8 & \uXXXX)
// ---------------------------------------------------------------------------

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static void append_utf8_cp(char *dst, size_t *io_o, size_t cap, uint32_t cp)
{
	size_t o = *io_o;
	if (cp < 0x80) {
		if (o + 2 <= cap) dst[o++] = (char)cp;
	} else if (cp < 0x800) {
		if (o + 3 <= cap) {
			dst[o++] = (char)(0xC0 | (cp >> 6));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp < 0x10000) {
		if (o + 4 <= cap) {
			dst[o++] = (char)(0xE0 | (cp >> 12));
			dst[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			dst[o++] = (char)(0x80 | (cp & 0x3F));
		}
	}
	*io_o = o;
}

static const char *json_skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		p++;
	return p;
}

static const char *json_read_string(const char *p, const char *end, char *out, size_t cap)
{
	if (out && cap > 0) out[0] = '\0';
	if (p >= end || *p != '"')
		return NULL;
	p++;
	size_t o = 0;
	while (p < end && *p != '"') {
		if (*p == '\\' && p + 1 < end) {
			p++;
			char esc = *p++;
			if (esc == '"' || esc == '\\' || esc == '/') {
				if (out && o + 2 <= cap) out[o++] = esc;
			} else if (esc == 'n' || esc == 'r' || esc == 't') {
				if (out && o + 2 <= cap) out[o++] = ' ';
			} else if (esc == 'u' && p + 4 <= end) {
				int h0 = hex_val(p[0]), h1 = hex_val(p[1]), h2 = hex_val(p[2]), h3 = hex_val(p[3]);
				if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
					uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
					p += 4;
					// Skip UTF-16 low surrogate pair if present
					if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 <= end && p[0] == '\\' && p[1] == 'u')
						p += 6;
					else if (out)
						append_utf8_cp(out, &o, cap, cp);
				}
			}
		} else {
			if (out && o + 2 <= cap) out[o++] = *p;
			p++;
		}
	}
	if (out && cap > 0) out[o] = '\0';
	if (p < end && *p == '"') p++;
	return p;
}

static const char *json_skip_value(const char *p, const char *end)
{
	p = json_skip_ws(p, end);
	if (p >= end) return end;
	if (*p == '"') {
		const char *n = json_read_string(p, end, NULL, 0);
		return n ? n : end;
	}
	if (*p == '{' || *p == '[') {
		int depth = 0;
		bool in_str = false;
		while (p < end) {
			if (in_str) {
				if (*p == '\\' && p + 1 < end) {
					p += 2;
					continue;
				}
				if (*p == '"') in_str = false;
			} else {
				if (*p == '"') in_str = true;
				else if (*p == '{' || *p == '[') depth++;
				else if (*p == '}' || *p == ']') {
					depth--;
					if (depth <= 0)
						return p + 1;
				}
			}
			p++;
		}
		return end;
	}
	while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\r' && *p != '\n')
		p++;
	return p;
}

static bool json_extract_string_field(
	const char *obj_start, const char *obj_end,
	const char *field_name, char *out, size_t cap)
{
	if (out && cap > 0) out[0] = '\0';
	const char *p = json_skip_ws(obj_start, obj_end);
	if (p >= obj_end || *p != '{')
		return false;
	p++;
	while (p < obj_end) {
		p = json_skip_ws(p, obj_end);
		if (p >= obj_end || *p == '}')
			break;
		if (*p == ',') {
			p++;
			continue;
		}
		char key[64];
		const char *after_k = json_read_string(p, obj_end, key, sizeof(key));
		if (!after_k) break;
		p = json_skip_ws(after_k, obj_end);
		if (p >= obj_end || *p != ':') break;
		p = json_skip_ws(p + 1, obj_end);
		if (strcmp(key, field_name) == 0 && p < obj_end && *p == '"') {
			return json_read_string(p, obj_end, out, cap) != NULL;
		}
		p = json_skip_value(p, obj_end);
	}
	return false;
}

static bool json_find_object_field(
	const char *obj_start, const char *obj_end,
	const char *field_name, const char **out_start, const char **out_end)
{
	const char *p = json_skip_ws(obj_start, obj_end);
	if (p >= obj_end || *p != '{')
		return false;
	p++;
	while (p < obj_end) {
		p = json_skip_ws(p, obj_end);
		if (p >= obj_end || *p == '}')
			break;
		if (*p == ',') {
			p++;
			continue;
		}
		char key[64];
		const char *after_k = json_read_string(p, obj_end, key, sizeof(key));
		if (!after_k) break;
		p = json_skip_ws(after_k, obj_end);
		if (p >= obj_end || *p != ':') break;
		p = json_skip_ws(p + 1, obj_end);
		const char *val_end = json_skip_value(p, obj_end);
		if (strcmp(key, field_name) == 0 && p < obj_end && *p == '{') {
			*out_start = p;
			*out_end = val_end;
			return true;
		}
		p = val_end;
	}
	return false;
}

static void normalize_deezer_http_url(char *url)
{
	if (!url || !url[0])
		return;
	if (strncasecmp(url, "https://", 8) == 0) {
		memmove(url + 4, url + 5, strlen(url + 5) + 1);
		memcpy(url, "http", 4);
	}
}

static bool append_unique_result(CoverNetResult *arr, int *io_count, const CoverNetResult *cand)
{
	if (!cand->cover_url[0] || *io_count >= COVER_NET_MAX_RESULTS)
		return false;
	// Skip Deezer placeholder blank covers ("images/cover//500x500" or empty hash)
	if (strstr(cand->cover_url, "/cover//") != NULL || strstr(cand->cover_url, "/artist//") != NULL)
		return false;
	for (int i = 0; i < *io_count; i++) {
		if (strcmp(arr[i].cover_url, cand->cover_url) == 0)
			return false;
	}
	arr[*io_count] = *cand;
	(*io_count)++;
	return true;
}

// Parse Deezer JSON array "data":[ { ... }, ... ]
// mode: 0 = /search (tracks), 1 = /search/album, 2 = /search/artist
static int parse_deezer_json(const char *json, size_t len, int mode, CoverNetResult *out, int *io_count)
{
	if (!json || len < 10)
		return 0;
	const char *end = json + len;
	const char *dp = strstr(json, "\"data\"");
	if (!dp || dp >= end)
		return 0;
	const char *arr = strchr(dp, '[');
	if (!arr || arr >= end)
		return 0;

	int added = 0;
	const char *p = arr + 1;
	while (p < end && *io_count < COVER_NET_MAX_RESULTS) {
		p = json_skip_ws(p, end);
		if (p >= end || *p == ']')
			break;
		if (*p == ',') {
			p++;
			continue;
		}
		if (*p != '{') {
			p = json_skip_value(p, end);
			continue;
		}
		const char *obj_end = json_skip_value(p, end);
		CoverNetResult r;
		memset(&r, 0, sizeof(r));

		if (mode == 0) {
			// Track search: title + artist.name + album.{title, cover_big, cover_medium}
			(void)json_extract_string_field(p, obj_end, "title_short", r.title, sizeof(r.title));
			if (!r.title[0])
				(void)json_extract_string_field(p, obj_end, "title", r.title, sizeof(r.title));

			const char *as = NULL, *ae = NULL;
			if (json_find_object_field(p, obj_end, "artist", &as, &ae))
				(void)json_extract_string_field(as, ae, "name", r.artist, sizeof(r.artist));

			const char *als = NULL, *ale = NULL;
			if (json_find_object_field(p, obj_end, "album", &als, &ale)) {
				(void)json_extract_string_field(als, ale, "title", r.album, sizeof(r.album));
				(void)json_extract_string_field(als, ale, "cover_big", r.cover_url, sizeof(r.cover_url));
				(void)json_extract_string_field(als, ale, "cover_medium", r.fallback_url, sizeof(r.fallback_url));
				if (!r.cover_url[0])
					snprintf(r.cover_url, sizeof(r.cover_url), "%s", r.fallback_url);
			}
			snprintf(r.badge, sizeof(r.badge), "Capa HD");
		} else if (mode == 1) {
			// Album search
			(void)json_extract_string_field(p, obj_end, "title", r.title, sizeof(r.title));
			snprintf(r.album, sizeof(r.album), "%s", r.title);
			const char *as = NULL, *ae = NULL;
			if (json_find_object_field(p, obj_end, "artist", &as, &ae))
				(void)json_extract_string_field(as, ae, "name", r.artist, sizeof(r.artist));
			(void)json_extract_string_field(p, obj_end, "cover_big", r.cover_url, sizeof(r.cover_url));
			(void)json_extract_string_field(p, obj_end, "cover_medium", r.fallback_url, sizeof(r.fallback_url));
			if (!r.cover_url[0])
				snprintf(r.cover_url, sizeof(r.cover_url), "%s", r.fallback_url);
			snprintf(r.badge, sizeof(r.badge), "Álbum");
		} else {
			// Artist search fallback
			(void)json_extract_string_field(p, obj_end, "name", r.artist, sizeof(r.artist));
			snprintf(r.title, sizeof(r.title), "%s", r.artist);
			snprintf(r.album, sizeof(r.album), "Foto do Artista");
			(void)json_extract_string_field(p, obj_end, "picture_big", r.cover_url, sizeof(r.cover_url));
			(void)json_extract_string_field(p, obj_end, "picture_medium", r.fallback_url, sizeof(r.fallback_url));
			if (!r.cover_url[0])
				snprintf(r.cover_url, sizeof(r.cover_url), "%s", r.fallback_url);
			snprintf(r.badge, sizeof(r.badge), "Artista");
		}

		normalize_deezer_http_url(r.cover_url);
		normalize_deezer_http_url(r.fallback_url);

		if (append_unique_result(out, io_count, &r))
			added++;
		p = obj_end;
	}
	return added;
}

static bool search_deezer_endpoint(CoverNet *cn, const char *endpoint, const char *query, int limit, int mode, CoverNetResult *out, int *io_count)
{
	if (!query || !query[0])
		return false;
	char enc[256];
	url_encode(query, enc, sizeof(enc));

	char url[384];
	snprintf(url, sizeof(url), "http://api.deezer.com%s?q=%s&limit=%d", endpoint, enc, limit);

	uint8_t *body = NULL;
	size_t blen = 0;
	if (!http_get(cn, url, HTTP_MAX_JSON_BYTES, &body, &blen))
		return false;

	parse_deezer_json((const char *)body, blen, mode, out, io_count);
	free(body);
	return true;
}

static bool run_deezer_search(CoverNet *cn, const char *query, CoverNetResult *out, int *out_count, bool *out_net_ok)
{
	*out_count = 0;
	*out_net_ok = false;

	char q_clean[COVER_NET_QUERY_MAX];
	clean_music_text(query, q_clean, sizeof(q_clean));
	if (!q_clean[0])
		return false;

	// 1) Track search (best match for song + album cover)
	bool ok = search_deezer_endpoint(cn, "/search", q_clean, 14, 0, out, out_count);
	if (ok) *out_net_ok = true;

	// 2) If few results, also try album search
	if (*out_net_ok && *out_count < 4) {
		(void)search_deezer_endpoint(cn, "/search/album", q_clean, 6, 1, out, out_count);
	}

	// 3) If query has " - " and still 0 results, try each half (Artist or Title)
	if (*out_net_ok && *out_count == 0) {
		const char *dash = strstr(q_clean, " - ");
		if (dash) {
			char left[96], right[96];
			size_t ll = (size_t)(dash - q_clean);
			if (ll >= sizeof(left)) ll = sizeof(left) - 1;
			memcpy(left, q_clean, ll);
			left[ll] = '\0';
			snprintf(right, sizeof(right), "%s", dash + 3);
			if (right[0])
				(void)search_deezer_endpoint(cn, "/search", right, 8, 0, out, out_count);
			if (*out_count == 0 && left[0])
				(void)search_deezer_endpoint(cn, "/search/artist", left, 4, 2, out, out_count);
		}
	}

	// 4) Final fallback: artist photo search
	if (*out_net_ok && *out_count == 0) {
		(void)search_deezer_endpoint(cn, "/search/artist", q_clean, 4, 2, out, out_count);
	}

	return *out_count > 0;
}

static bool download_and_save_cover(
	CoverNet *cn, const CoverNetResult *item,
	const char *target_track_path, bool for_whole_folder,
	char *out_saved, size_t out_cap)
{
	if (!item || !target_track_path || !target_track_path[0])
		return false;

	const char *urls[2] = { item->cover_url, item->fallback_url };
	for (int u = 0; u < 2; u++) {
		if (!urls[u] || !urls[u][0])
			continue;
		uint8_t *img = NULL;
		size_t ilen = 0;
		if (!http_get(cn, urls[u], HTTP_MAX_IMG_BYTES, &img, &ilen))
			continue;

		const char *ext = ".jpg";
		if (ilen >= 4 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G')
			ext = ".png";

		bool saved = metadata_save_cover_bytes(
			img, ilen, ext, target_track_path, for_whole_folder, out_saved, out_cap);
		free(img);
		if (saved)
			return true;
	}
	return false;
}

static void worker_loop(CoverNet *cn)
{
	while (cn->running) {
		PendingJobKind job = JOB_NONE;
		char query[COVER_NET_QUERY_MAX] = {0};
		char alt_query[COVER_NET_QUERY_MAX] = {0};
		CoverNetResult item;
		memset(&item, 0, sizeof(item));
		char track_path[COVER_NET_PATH_MAX] = {0};
		bool whole_folder = false;

		pthread_mutex_lock(&cn->lock);
		if (cn->manual_job != JOB_NONE) {
			job = cn->manual_job;
			cn->manual_job = JOB_NONE;
			snprintf(query, sizeof(query), "%s", cn->manual_query);
			item = cn->manual_item;
			snprintf(track_path, sizeof(track_path), "%s", cn->manual_track_path);
			whole_folder = cn->manual_whole_folder;
		} else if (cn->auto_pending) {
			job = JOB_AUTO;
			cn->auto_pending = false;
			snprintf(query, sizeof(query), "%s", cn->auto_query);
			snprintf(alt_query, sizeof(alt_query), "%s", cn->auto_alt_query);
			snprintf(track_path, sizeof(track_path), "%s", cn->auto_track_path);
		}
		pthread_mutex_unlock(&cn->lock);

		if (job == JOB_NONE) {
			sleep_ms(30);
			continue;
		}

		bool net_up = has_network_link();
		if (!net_up) {
			pthread_mutex_lock(&cn->lock);
			cn->snap.online = false;
			cn->snap.state = COVER_NET_IDLE;
			if (job != JOB_AUTO) {
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Sem conexão de rede no Xbox 360");
				snprintf(cn->snap.last_error, sizeof(cn->snap.last_error), "Conecte o Xbox no Wi-Fi ou Cabo para baixar capas");
				cn->snap.result_count = 0;
				cn->snap.search_seq++;
			}
			pthread_mutex_unlock(&cn->lock);
			continue;
		}

		if (job == JOB_SEARCH) {
			pthread_mutex_lock(&cn->lock);
			cn->snap.online = true;
			cn->snap.state = COVER_NET_SEARCHING;
			snprintf(cn->snap.query, sizeof(cn->snap.query), "%s", query);
			snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Buscando capas na internet (Deezer)…");
			cn->snap.last_error[0] = '\0';
			pthread_mutex_unlock(&cn->lock);

			CoverNetResult found[COVER_NET_MAX_RESULTS];
			int count = 0;
			bool net_ok = false;
			run_deezer_search(cn, query, found, &count, &net_ok);

			pthread_mutex_lock(&cn->lock);
			cn->snap.online = net_ok;
			cn->snap.state = COVER_NET_IDLE;
			cn->snap.result_count = count;
			if (count > 0) {
				memcpy(cn->snap.results, found, (size_t)count * sizeof(CoverNetResult));
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text),
					"%d capas encontradas · Aperte A para baixar!", count);
				cn->snap.last_error[0] = '\0';
			} else if (!net_ok) {
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text),
					"Não foi possível conectar ao servidor Deezer");
				snprintf(cn->snap.last_error, sizeof(cn->snap.last_error),
					"Verifique a internet do Xbox ou tente novamente");
			} else {
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text),
					"Nenhuma capa encontrada · Aperte Y para digitar outro nome");
				cn->snap.last_error[0] = '\0';
			}
			cn->snap.search_seq++;
			pthread_mutex_unlock(&cn->lock);
		} else if (job == JOB_DOWNLOAD) {
			pthread_mutex_lock(&cn->lock);
			cn->snap.online = true;
			cn->snap.state = COVER_NET_DOWNLOADING;
			snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Baixando imagem HD da capa…");
			cn->snap.last_error[0] = '\0';
			pthread_mutex_unlock(&cn->lock);

			char saved_file[COVER_NET_PATH_MAX] = {0};
			bool ok = download_and_save_cover(cn, &item, track_path, whole_folder, saved_file, sizeof(saved_file));

			pthread_mutex_lock(&cn->lock);
			cn->snap.state = COVER_NET_IDLE;
			if (ok) {
				cn->snap.online = true;
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text),
					whole_folder ? "Capa baixada e aplicada na pasta toda!" : "Capa baixada e aplicada na música!");
				snprintf(cn->snap.last_saved_track, sizeof(cn->snap.last_saved_track), "%s", track_path);
				snprintf(cn->snap.last_saved_file, sizeof(cn->snap.last_saved_file), "%s", saved_file);
				snprintf(cn->snap.last_saved_label, sizeof(cn->snap.last_saved_label), "%s",
					item.title[0] ? item.title : item.artist);
				cn->snap.last_done_was_auto = false;
				cn->snap.last_done_whole_folder = whole_folder;
				cn->snap.done_seq++;
			} else {
				snprintf(cn->snap.status_text, sizeof(cn->snap.status_text),
					"Falha ao baixar ou salvar a capa no USB");
				snprintf(cn->snap.last_error, sizeof(cn->snap.last_error),
					"Tente outra capa da lista ou verifique o USB");
			}
			pthread_mutex_unlock(&cn->lock);
		} else if (job == JOB_AUTO) {
			pthread_mutex_lock(&cn->lock);
			cn->snap.online = true;
			cn->snap.state = COVER_NET_AUTO_FETCHING;
			pthread_mutex_unlock(&cn->lock);

			CoverNetResult found[COVER_NET_MAX_RESULTS];
			int count = 0;
			bool net_ok = false;
			if (!run_deezer_search(cn, query, found, &count, &net_ok) && net_ok && alt_query[0]) {
				run_deezer_search(cn, alt_query, found, &count, &net_ok);
			}

			char saved_file[COVER_NET_PATH_MAX] = {0};
			bool saved = false;
			if (count > 0 && cn->running) {
				saved = download_and_save_cover(cn, &found[0], track_path, false, saved_file, sizeof(saved_file));
			}

			pthread_mutex_lock(&cn->lock);
			cn->snap.online = net_ok;
			cn->snap.state = COVER_NET_IDLE;
			if (saved) {
				snprintf(cn->snap.last_saved_track, sizeof(cn->snap.last_saved_track), "%s", track_path);
				snprintf(cn->snap.last_saved_file, sizeof(cn->snap.last_saved_file), "%s", saved_file);
				snprintf(cn->snap.last_saved_label, sizeof(cn->snap.last_saved_label), "%s",
					found[0].title[0] ? found[0].title : found[0].artist);
				cn->snap.last_done_was_auto = true;
				cn->snap.last_done_whole_folder = false;
				cn->snap.done_seq++;
			}
			pthread_mutex_unlock(&cn->lock);
		}
	}
}

#ifndef WAVE360_HOST_TEST
static uint32_t cover_net_thread_entry(void *ctx)
{
	worker_loop((CoverNet *)ctx);
	return 0;
}
#else
static void *cover_net_thread_entry(void *ctx)
{
	worker_loop((CoverNet *)ctx);
	return NULL;
}
#endif

CoverNet *cover_net_create(void)
{
	CoverNet *cn = (CoverNet *)calloc(1, sizeof(CoverNet));
	if (!cn)
		return NULL;

	pthread_mutex_init(&cn->lock, NULL);
	cn->running = 1;
	cn->snap.state = COVER_NET_IDLE;
	cn->snap.online = true;
	snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Pronto para buscar capas online (Deezer)");

#ifndef WAVE360_HOST_TEST
	// Run background online cover downloader on Core 1 (HW thread 3) with 192 KB stack
	NTSTATUS st = xsdk_thread_create_on(&cn->thread_handle, 192 * 1024, cover_net_thread_entry, cn, 3);
	if (!NT_SUCCESS(st)) {
		cn->running = 0;
		pthread_mutex_destroy(&cn->lock);
		free(cn);
		return NULL;
	}
#else
	if (pthread_create(&cn->thread_handle, NULL, cover_net_thread_entry, cn) != 0) {
		cn->running = 0;
		pthread_mutex_destroy(&cn->lock);
		free(cn);
		return NULL;
	}
	cn->thread_started = true;
#endif

	return cn;
}

void cover_net_destroy(CoverNet *cn)
{
	if (!cn)
		return;
	cn->running = 0;
#ifndef WAVE360_HOST_TEST
	if (cn->thread_handle) {
		NtWaitForSingleObjectEx(cn->thread_handle, 0, 0, NULL);
		NtClose(cn->thread_handle);
		cn->thread_handle = 0;
	}
#else
	if (cn->thread_started) {
		pthread_join(cn->thread_handle, NULL);
		cn->thread_started = false;
	}
#endif
	pthread_mutex_destroy(&cn->lock);
	free(cn);
}

void cover_net_request_search(CoverNet *cn, const char *query)
{
	if (!cn || !query || !query[0])
		return;
	pthread_mutex_lock(&cn->lock);
	snprintf(cn->manual_query, sizeof(cn->manual_query), "%s", query);
	cn->manual_job = JOB_SEARCH;
	snprintf(cn->snap.query, sizeof(cn->snap.query), "%s", query);
	snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Buscando capas na internet (Deezer)…");
	cn->snap.last_error[0] = '\0';
	pthread_mutex_unlock(&cn->lock);
}

void cover_net_request_download(
	CoverNet *cn, const CoverNetResult *item,
	const char *target_track_path, bool for_whole_folder)
{
	if (!cn || !item || !target_track_path || !target_track_path[0])
		return;
	pthread_mutex_lock(&cn->lock);
	cn->manual_item = *item;
	snprintf(cn->manual_track_path, sizeof(cn->manual_track_path), "%s", target_track_path);
	cn->manual_whole_folder = for_whole_folder;
	cn->manual_job = JOB_DOWNLOAD;
	snprintf(cn->snap.status_text, sizeof(cn->snap.status_text), "Baixando imagem HD da capa…");
	cn->snap.last_error[0] = '\0';
	pthread_mutex_unlock(&cn->lock);
}

void cover_net_request_auto(
	CoverNet *cn, const char *track_path,
	const char *title, const char *artist, const char *album)
{
	if (!cn || !track_path || !track_path[0])
		return;

	char q[COVER_NET_QUERY_MAX];
	cover_net_build_query(title, artist, album, track_path, q, sizeof(q));
	if (!q[0])
		return;

	// Build alternative fallback query from filename alone if tags differed
	char alt[COVER_NET_QUERY_MAX] = {0};
	cover_net_build_query(NULL, NULL, NULL, track_path, alt, sizeof(alt));
	if (strcasecmp(alt, q) == 0)
		alt[0] = '\0';

	pthread_mutex_lock(&cn->lock);
	snprintf(cn->auto_track_path, sizeof(cn->auto_track_path), "%s", track_path);
	snprintf(cn->auto_query, sizeof(cn->auto_query), "%s", q);
	snprintf(cn->auto_alt_query, sizeof(cn->auto_alt_query), "%s", alt);
	cn->auto_pending = true;
	pthread_mutex_unlock(&cn->lock);
}

void cover_net_get_snapshot(CoverNet *cn, CoverNetSnapshot *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!cn)
		return;
	pthread_mutex_lock(&cn->lock);
	*out = cn->snap;
	pthread_mutex_unlock(&cn->lock);
}
