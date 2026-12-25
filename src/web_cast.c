#include "web_cast.h"
#include "browser.h"
#include "metadata.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef WAVE360_HOST_TEST
#include "xsdk/kernel.h"
#include "xsdk/net.h"
#include "xsdk/thread.h"
#endif

enum {
	WCAST_CMD_QUEUE_CAP = 32,
	WCAST_MAX_CAST_BYTES = 24 * 1024 * 1024,
	WCAST_MAX_UPLOAD_BYTES = 64 * 1024 * 1024,
	WCAST_MAX_COVER_BYTES = 8 * 1024 * 1024,
	WCAST_MAX_LIVE_CHUNK = 1024 * 1024,
	WCAST_SSDP_PORT = 1900,
	WCAST_MAX_PL_SNAP = PLAYLIST_MAX_COUNT,
};

typedef struct {
	char name[PLAYLIST_MAX_NAME];
	int track_count;
	char (*tracks)[BROWSER_MAX_PATH];
} PlSnapItem;

struct WebCastServer {
	AudioEngine *audio;
	LyricsStore *lyrics;
	volatile int running;
	int http_fd;
	int ssdp_fd;
	uint16_t bound_port;
	uint16_t preferred_port;
	bool ssdp_ok;

	pthread_mutex_t lock;
	FtpDriveMap drives[FTP_MAX_DRIVES];
	int drive_count;

	// Network snapshot
	bool link_up;
	bool has_ip;
	uint32_t ip_be;
	char ip_str[32];
	char url_str[64];
	char uuid[64];
	int active_clients;
	uint32_t cast_count;
	uint32_t upload_count;
	uint32_t dlna_count;
	char last_event[96];

	// UI state mirrored from main.c
	bool ui_shuffle;
	int ui_repeat;
	int ui_layout;
	char ui_drive_label[32];
	int ui_lang; // 0=PT 1=EN (v1.6.6)
	int ui_heat_sec;
	int ui_heat_level;
	char config_drive_root[32]; // native root for Wave360_Lang.txt (v1.6.6)

	// Playlist snapshot mirrored from main.c
	PlSnapItem pl_snap[WCAST_MAX_PL_SNAP];
	int pl_snap_count;

	// DLNA AVTransport state
	char dlna_uri[BROWSER_MAX_PATH];
	char dlna_meta[1024];
	char dlna_title[META_TEXT_MAX];
	char dlna_artist[META_TEXT_MAX];
	char dlna_album[META_TEXT_MAX];
	bool dlna_muted;
	float dlna_pre_mute_vol;

	// Command ring buffer (web_cast -> main.c)
	WebCastCommand cmd_q[WCAST_CMD_QUEUE_CAP];
	int cmd_head;
	int cmd_tail;

	// Dedicated real-time Karaoke WebSocket microphone thread
	volatile int ws_mic_fd;
	volatile int ws_mic_stop;
	volatile int ws_mic_running;
	volatile uint32_t ws_mic_rx_pkts;
	uint32_t ws_mic_rate;
	uint8_t ws_prebuf[4096];
	size_t ws_pre_len;
	uint8_t ws_rbuf[24576];
#ifndef WAVE360_HOST_TEST
	HANDLE ws_mic_thread;
#else
	pthread_t ws_mic_thread;
	bool ws_mic_thread_started;
#endif
	// Up to 4 simultaneous phone microphones (v1.6.4). Channel 0 above keeps the
	// legacy fields/thread exactly as before; channels 1..3 each own a thread,
	// socket, rate and buffers, pushing into their own audio-engine channel.
	// A 5th phone gets a clean "busy" rejection instead of stealing a slot.
	volatile int ws_mic_chan_fd[4];
	volatile int ws_mic_chan_stop[4];
	volatile int ws_mic_chan_running[4];
	volatile uint32_t ws_mic_chan_rx_pkts[4];
	volatile uint32_t ws_mic_chan_gen[4]; // incremented for each new phone taking the slot
	uint32_t ws_mic_chan_rate[4];
	uint8_t ws_chan_prebuf[4][4096];
	size_t ws_chan_pre_len[4];
	uint8_t ws_chan_rbuf[4][24576];
#ifndef WAVE360_HOST_TEST
	HANDLE ws_mic_chan_thread[4];
#else
	pthread_t ws_mic_chan_thread[4];
	bool ws_mic_chan_thread_started[4];
#endif

#ifndef WAVE360_HOST_TEST
	HANDLE thread_handle;
#else
	pthread_t thread_handle;
	bool thread_started;
#endif
};

static void wcast_sleep_ms(int ms)
{
#ifndef WAVE360_HOST_TEST
	xsdk_thread_sleep((uint32_t)ms);
#else
	usleep((useconds_t)ms * 1000u);
#endif
}

static void wcast_set_nonblock(int fd)
{
	if (fd < 0)
		return;
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0)
		(void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void wcast_set_nodelay(int fd)
{
	if (fd < 0)
		return;
#ifdef TCP_NODELAY
	int one = 1;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#endif
}

static void wcast_push_cmd(WebCastServer *srv, const WebCastCommand *cmd)
{
	if (!srv || !cmd)
		return;
	pthread_mutex_lock(&srv->lock);
	int next = (srv->cmd_tail + 1) % WCAST_CMD_QUEUE_CAP;
	if (next != srv->cmd_head) {
		srv->cmd_q[srv->cmd_tail] = *cmd;
		srv->cmd_tail = next;
	}
	pthread_mutex_unlock(&srv->lock);
}

static void wcast_set_event(WebCastServer *srv, const char *fmt, ...)
{
	char buf[96];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	pthread_mutex_lock(&srv->lock);
	snprintf(srv->last_event, sizeof(srv->last_event), "%s", buf);
	pthread_mutex_unlock(&srv->lock);
}

static void wcast_refresh_net(WebCastServer *srv)
{
	bool link_up = false;
	bool has_ip = false;
	uint32_t ip_be = 0;
	char ip_str[32] = "0.0.0.0";

#ifndef WAVE360_HOST_TEST
	uint32_t link = 0;
	if (xsdk_net_link(&link) == 0 && (link & XSDK_NET_LINK_ACTIVE) != 0)
		link_up = true;
	struct in_addr addr;
	addr.s_addr = 0;
	if (xsdk_net_address(&addr) == 0 && addr.s_addr != 0) {
		has_ip = true;
		ip_be = addr.s_addr;
		const uint8_t *b = (const uint8_t *)&addr.s_addr;
		snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
	}
#else
	link_up = true;
	has_ip = true;
	ip_be = htonl(0x7F000001u);
	snprintf(ip_str, sizeof(ip_str), "127.0.0.1");
#endif

	pthread_mutex_lock(&srv->lock);
	srv->link_up = link_up;
	srv->has_ip = has_ip;
	srv->ip_be = ip_be;
	snprintf(srv->ip_str, sizeof(srv->ip_str), "%s", ip_str);
	if (has_ip && srv->bound_port > 0) {
		if (srv->bound_port == 80)
			snprintf(srv->url_str, sizeof(srv->url_str), "http://%s/", ip_str);
		else
			snprintf(srv->url_str, sizeof(srv->url_str), "http://%s:%u/", ip_str, (unsigned)srv->bound_port);
	} else {
		srv->url_str[0] = '\0';
	}
	uint32_t host_ip = ntohl(ip_be);
	snprintf(srv->uuid, sizeof(srv->uuid),
		"c31e5710-3600-4d15-9a55-%04x%08x", (unsigned)srv->bound_port, (unsigned)host_ip);
	pthread_mutex_unlock(&srv->lock);
}

// ---------------------------------------------------------------------------
// String / URL / JSON / XML helpers
// ---------------------------------------------------------------------------
static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool str_contains_ci(const char *hay, const char *needle)
{
	if (!hay || !needle || !needle[0])
		return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return true;
	}
	return false;
}

static void url_decode(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t o = 0;
	for (size_t i = 0; src[i] && o + 1 < cap; i++) {
		if (src[i] == '%' && src[i + 1] && src[i + 2]) {
			int hi = hex_nibble(src[i + 1]);
			int lo = hex_nibble(src[i + 2]);
			if (hi >= 0 && lo >= 0) {
				dst[o++] = (char)((hi << 4) | lo);
				i += 2;
				continue;
			}
		} else if (src[i] == '+') {
			dst[o++] = ' ';
			continue;
		}
		dst[o++] = src[i];
	}
	dst[o] = '\0';
}

static bool query_param(const char *query, const char *key, char *out, size_t cap)
{
	if (!out || cap == 0)
		return false;
	out[0] = '\0';
	if (!query || !key || !key[0])
		return false;
	size_t klen = strlen(key);
	const char *p = query;
	while (*p) {
		if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
			const char *vs = p + klen + 1;
			const char *ve = strchr(vs, '&');
			size_t vlen = ve ? (size_t)(ve - vs) : strlen(vs);
			char raw[BROWSER_MAX_PATH];
			if (vlen >= sizeof(raw))
				vlen = sizeof(raw) - 1;
			memcpy(raw, vs, vlen);
			raw[vlen] = '\0';
			url_decode(raw, out, cap);
			return true;
		}
		const char *amp = strchr(p, '&');
		if (!amp)
			break;
		p = amp + 1;
	}
	return false;
}

static void json_escape(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t o = 0;
	for (size_t i = 0; src[i] && o + 2 < cap; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '"' || c == '\\') {
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c == '\n') {
			dst[o++] = '\\';
			dst[o++] = 'n';
		} else if (c == '\r') {
			dst[o++] = '\\';
			dst[o++] = 'r';
		} else if (c == '\t') {
			dst[o++] = '\\';
			dst[o++] = 't';
		} else if (c < 0x20) {
			dst[o++] = ' ';
		} else {
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
}

static void xml_unescape(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t o = 0;
	for (size_t i = 0; src[i] && o + 1 < cap; ) {
		if (src[i] == '&') {
			if (strncmp(src + i, "&amp;", 5) == 0) { dst[o++] = '&'; i += 5; continue; }
			if (strncmp(src + i, "&lt;", 4) == 0) { dst[o++] = '<'; i += 4; continue; }
			if (strncmp(src + i, "&gt;", 4) == 0) { dst[o++] = '>'; i += 4; continue; }
			if (strncmp(src + i, "&quot;", 6) == 0) { dst[o++] = '"'; i += 6; continue; }
			if (strncmp(src + i, "&apos;", 6) == 0) { dst[o++] = '\''; i += 6; continue; }
		}
		dst[o++] = src[i++];
	}
	dst[o] = '\0';
}

static void xml_escape(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t o = 0;
	for (size_t i = 0; src[i] && o + 7 < cap; i++) {
		char c = src[i];
		if (c == '&') { memcpy(dst + o, "&amp;", 5); o += 5; }
		else if (c == '<') { memcpy(dst + o, "&lt;", 4); o += 4; }
		else if (c == '>') { memcpy(dst + o, "&gt;", 4); o += 4; }
		else if (c == '"') { memcpy(dst + o, "&quot;", 6); o += 6; }
		else dst[o++] = c;
	}
	dst[o] = '\0';
}

// Extract text inside <tag ...>VALUE</tag> or <ns:tag>VALUE</ns:tag>
static bool xml_extract_tag(const char *xml, const char *local_name, char *out, size_t cap)
{
	if (!xml || !local_name || !out || cap == 0)
		return false;
	out[0] = '\0';
	size_t nlen = strlen(local_name);
	const char *p = xml;
	while ((p = strchr(p, '<')) != NULL) {
		p++;
		if (*p == '/' || *p == '?' || *p == '!')
			continue;
		// Skip optional namespace prefix (e.g. "dc:" or "u:")
		const char *name_start = p;
		const char *tag_end = strchr(p, '>');
		if (!tag_end)
			break;
		const char *space = name_start;
		while (space < tag_end && *space != ' ' && *space != '\t' && *space != '/')
			space++;
		const char *colon = NULL;
		for (const char *q = name_start; q < space; q++) {
			if (*q == ':') colon = q;
		}
		const char *lname = colon ? (colon + 1) : name_start;
		size_t llen = (size_t)(space - lname);
		if (llen == nlen && strncasecmp(lname, local_name, nlen) == 0) {
			if (tag_end > name_start && tag_end[-1] == '/')
				return false; // Self-closing empty tag
			const char *val_start = tag_end + 1;
			// Find closing </...local_name>
			const char *c = val_start;
			const char *val_end = NULL;
			while ((c = strstr(c, "</")) != NULL) {
				const char *ce = strchr(c + 2, '>');
				if (!ce) break;
				const char *cn = c + 2;
				const char *cc = NULL;
				for (const char *q = cn; q < ce; q++) {
					if (*q == ':') cc = q;
				}
				const char *cl = cc ? (cc + 1) : cn;
				size_t clen = (size_t)(ce - cl);
				if (clen == nlen && strncasecmp(cl, local_name, nlen) == 0) {
					val_end = c;
					break;
				}
				c = ce + 1;
			}
			if (!val_end)
				return false;
			size_t raw_len = (size_t)(val_end - val_start);
			char *tmp = (char *)malloc(raw_len + 1);
			if (!tmp)
				return false;
			memcpy(tmp, val_start, raw_len);
			tmp[raw_len] = '\0';
			xml_unescape(tmp, out, cap);
			free(tmp);
			return true;
		}
		p = tag_end + 1;
	}
	return false;
}

static void sanitize_fatx_filename(const char *src, char *dst, size_t cap)
{
	if (!dst || cap < 8)
		return;
	const char *base = src ? src : "audio.mp3";
	const char *s1 = strrchr(base, '/');
	const char *s2 = strrchr(base, '\\');
	if (s2 && (!s1 || s2 > s1)) s1 = s2;
	if (s1) base = s1 + 1;

	const char *dot = strrchr(base, '.');
	char ext[12] = { 0 };
	size_t stem_len = strlen(base);
	if (dot && dot > base && strlen(dot) < sizeof(ext)) {
		snprintf(ext, sizeof(ext), "%s", dot);
		stem_len = (size_t)(dot - base);
	}

	size_t max_stem = 40 - strlen(ext);
	if (max_stem + strlen(ext) + 1 > cap)
		max_stem = cap - strlen(ext) - 1;
	if (max_stem < 4)
		max_stem = 4;

	size_t o = 0;
	for (size_t i = 0; i < stem_len && o < max_stem; i++) {
		unsigned char c = (unsigned char)base[i];
		if (c < 0x20 || c > 0x7E || c == '/' || c == '\\' || c == ':' || c == '*' ||
		    c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
			dst[o++] = '_';
		} else {
			dst[o++] = (char)c;
		}
	}
	while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '.'))
		o--;
	if (o == 0) {
		memcpy(dst, "faixa", 5);
		o = 5;
	}
	dst[o] = '\0';
	snprintf(dst + o, cap - o, "%s", ext);
}

static bool send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t sent = 0;
	int idle_ms = 0;
	while (sent < len) {
		ssize_t n = send(fd, p + sent, len - sent, 0);
		if (n > 0) {
			sent += (size_t)n;
			idle_ms = 0;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
			int pr = poll(&pfd, 1, 100);
			if (pr < 0 && errno != EINTR)
				return false;
			idle_ms += 100;
			if (idle_ms > 5000)
				return false;
		} else {
			return false;
		}
	}
	return true;
}

static void send_http_response(int fd, int code, const char *status, const char *ctype, const void *body, size_t len)
{
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
		"HTTP/1.1 %d %s\r\n"
		"Content-Type: %s\r\n"
		"Content-Length: %zu\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"Cache-Control: no-cache\r\n"
		"Connection: close\r\n\r\n",
		code, status, ctype, len);
	if (send_all(fd, hdr, (size_t)hlen) && body && len > 0)
		(void)send_all(fd, body, len);
}

static void send_json(int fd, int code, const char *json)
{
	send_http_response(fd, code, code == 200 ? "OK" : "Error",
		"application/json; charset=utf-8", json, strlen(json));
}

// ---------------------------------------------------------------------------
// Dedicated same-origin AudioWorklet module (GET /karaoke-worklet.js)
// Fixes detached-buffer reallocation (stores chunkN) and outputs explicit silence
// so Blink never suspends pulling the audio graph while keeping zero local loopback.
static const char g_karaoke_worklet_js[] =
"class KM extends AudioWorkletProcessor{\n"
"constructor(o){super();const p=(o&&o.processorOptions)||{};"
"this.step=(p.inRate||sampleRate||48000)/(p.outRate||24000);"
"this.chunkN=Math.max(128,(p.chunkN|0)||384);"
"this.pos=0;this.prev=0;this.hasP=false;"
"this.out=new Int16Array(this.chunkN);this.n=0;this.sq=0;this.sqn=0;}\n"
"process(ins,outs){"
"const outCh=outs&&outs[0]&&outs[0][0];if(outCh)outCh.fill(0);"
"const ch=ins&&ins[0]&&ins[0][0];if(!ch||!ch.length)return true;"
"const len=ch.length;for(let i=0;i<len;i++)this.sq+=ch[i]*ch[i];this.sqn+=len;"
"while(this.pos<len){const k=this.pos|0,f=this.pos-k,s1=ch[k];"
"const s0=(k===0)?(this.hasP?this.prev:s1):ch[k-1];"
"let s=s0+(s1-s0)*f;if(s>1)s=1;else if(s<-1)s=-1;"
"this.out[this.n++]=(s*32767)|0;"
"if(this.n>=this.chunkN){"
"const vu=Math.min(100,Math.round(Math.sqrt(this.sq/Math.max(1,this.sqn))*340));"
"const ab=this.out.buffer;this.port.postMessage({ab:ab,vu:vu},[ab]);"
"this.out=new Int16Array(this.chunkN);this.n=0;this.sq=0;this.sqn=0;}"
"this.pos+=this.step;}"
"this.prev=ch[len-1];this.hasP=true;this.pos-=len;if(this.pos<0)this.pos=0;return true;}\n"
"}\n"
"registerProcessor('km',KM);\n";

// Embedded Responsive Brazilian Portuguese Mobile Web App (GET /)
// Zero external dependencies — works 100% offline on local Wi-Fi!
// ---------------------------------------------------------------------------
static const char g_web_ui_html[] =
"<!DOCTYPE html><html lang=\"pt-BR\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no\">"
"<title>Celestrino 360 - Controle & Cast</title><style>"
":root{--bg:#0b101b;--card:#141d2e;--card2:#1a253b;--acc:#1ee06b;--acc2:#2fb8ff;--txt:#f2f6ff;--mut:#8fa3c2;--bdr:#253450}"
"*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}"
"body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:linear-gradient(160deg,#080d17,#10192b);color:var(--txt);min-height:100vh;padding-bottom:76px}"
".top{position:sticky;top:0;z-index:20;background:rgba(11,16,27,.92);backdrop-filter:blur(10px);border-bottom:1px solid var(--bdr);padding:12px 16px;display:flex;align-items:center;justify-content:space-between}"
".brand h1{font-size:18px;letter-spacing:.3px}.brand small{color:var(--mut);font-size:11px}"
".pill{font-size:11px;padding:4px 10px;border-radius:99px;background:rgba(30,224,107,.14);color:var(--acc);border:1px solid rgba(30,224,107,.35);font-weight:600}"
".wrap{max-width:520px;margin:0 auto;padding:14px}"
".tab{display:none}.tab.on{display:block}"
".card{background:var(--card);border:1px solid var(--bdr);border-radius:16px;padding:14px;margin-bottom:12px}"
".artbox{display:flex;gap:14px;align-items:center}"
".art{width:88px;height:88px;border-radius:12px;background:#1c2740;object-fit:cover;flex-shrink:0;border:1px solid var(--bdr)}"
".meta{min-width:0;flex:1}.meta h2{font-size:16px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
".meta p{font-size:13px;color:var(--mut);white-space:nowrap;overflow:hidden;text-overflow:ellipsis;margin-top:3px}"
".srcbadge{display:inline-block;margin-top:6px;font-size:10px;padding:2px 8px;border-radius:99px;background:rgba(47,184,255,.15);color:var(--acc2);font-weight:700}"
".prog{margin-top:12px}.bar{height:6px;background:#22314e;border-radius:99px;overflow:hidden}.fill{height:100%;background:linear-gradient(90deg,var(--acc),var(--acc2));width:0%}"
".times{display:flex;justify-content:space-between;font-size:11px;color:var(--mut);margin-top:5px}"
".ctrl{display:flex;align-items:center;justify-content:center;gap:10px;margin-top:12px}"
".btn{background:var(--card2);color:var(--txt);border:1px solid var(--bdr);border-radius:12px;padding:10px 14px;font-size:14px;font-weight:600;cursor:pointer}"
".btn:active{transform:scale(.96)}.btn.big{background:var(--acc);color:#06170d;border:none;border-radius:50%;width:58px;height:58px;font-size:22px}"
".btn.sm{padding:8px 11px;font-size:12px}.btn.on{border-color:var(--acc);color:var(--acc);background:rgba(30,224,107,.12)}"
".btn.full{width:100%;padding:12px;background:linear-gradient(90deg,#16c960,#1ca8e8);color:#04130a;border:none;font-size:15px}"
".row{display:flex;align-items:center;gap:10px;margin-top:10px}"
"input[type=range]{flex:1;accent-color:var(--acc)}"
"input[type=text],select{width:100%;background:#0e1524;color:var(--txt);border:1px solid var(--bdr);border-radius:10px;padding:10px 12px;font-size:14px;margin-top:6px}"
".eqgrid{display:grid;grid-template-columns:repeat(3,1fr);gap:7px;margin-top:8px}"
".eqb{background:#101829;color:var(--mut);border:1px solid var(--bdr);border-radius:9px;padding:8px 4px;font-size:11px;font-weight:600;cursor:pointer}"
".eqb.on{background:rgba(30,224,107,.18);color:var(--acc);border-color:var(--acc)}"
".list{display:flex;flex-direction:column;gap:7px;margin-top:8px}"
".item{background:#101829;border:1px solid var(--bdr);border-radius:11px;padding:10px 12px;display:flex;justify-content:space-between;align-items:center;cursor:pointer;gap:8px}"
".item span{font-size:13px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}.item small{color:var(--mut);font-size:11px;flex-shrink:0}"
".nav{position:fixed;bottom:0;left:0;right:0;background:rgba(11,16,27,.96);border-top:1px solid var(--bdr);display:grid;grid-template-columns:repeat(5,1fr);z-index:30}"
".nav button{background:none;border:none;color:var(--mut);padding:11px 4px 12px;font-size:11px;font-weight:600;cursor:pointer}"
".nav button.on{color:var(--acc);border-top:2px solid var(--acc)}"
".hint{font-size:12px;color:var(--mut);line-height:1.45;margin-top:6px}.hint b{color:var(--txt)}"
".msg{font-size:12px;color:var(--acc2);margin-top:8px;min-height:16px}"
".chk{display:flex;align-items:center;gap:8px;font-size:13px;margin-top:10px;color:var(--txt)}"
"textarea{width:100%;min-height:110px;background:#0e1524;color:var(--txt);border:1px solid var(--bdr);border-radius:10px;padding:10px;font-size:12px;font-family:monospace;margin-top:8px;resize:vertical}"
".btn.danger{background:linear-gradient(90deg,#e53955,#ff6b4a);color:#fff;border:none}"
".vubar{height:10px;background:#101829;border:1px solid var(--bdr);border-radius:99px;overflow:hidden;margin-top:10px}"
".vufill{height:100%;width:0%;background:linear-gradient(90deg,#1ee06b,#f5d042,#ff5252);transition:width 70ms linear}"
".seg{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;margin-top:6px}"
".seg4{display:grid;grid-template-columns:repeat(4,1fr);gap:6px;margin-top:6px}"
".codebox{background:#090f1c;border:1px solid var(--bdr);border-radius:8px;padding:8px 10px;font-size:11px;font-family:monospace;color:var(--acc2);word-break:break-all;margin-top:6px}"
"details.guide{margin-top:10px;background:#0e1627;border:1px solid var(--bdr);border-radius:12px;padding:10px 12px}"
"details.guide summary{font-size:12px;font-weight:700;color:var(--acc2);cursor:pointer}"
".diag{font-size:11px;font-family:monospace;color:var(--mut);background:#0c1322;border:1px solid var(--bdr);border-radius:8px;padding:6px 9px;margin-top:8px;line-height:1.45}"
".diag b{color:var(--acc)}.diag.warn b{color:#f5d042}"
"</style></head><body>"
"<div class=\"top\"><div class=\"brand\"><h1>Celestrino 360</h1><small>João Vitor Celestrino • Wi-Fi Cast &amp; DLNA</small></div>"
"<div style=\"display:flex;gap:6px;align-items:center\"><button class=\"btn sm\" id=\"blang\" onclick=\"toggleLang()\">EN</button><div class=\"pill\" id=\"pill\">Conectando...</div></div></div>"
"<div class=\"wrap\">"

"<section id=\"t0\" class=\"tab on\">"
"<div class=\"card\"><div class=\"artbox\"><img id=\"art\" class=\"art\" alt=\"Capa\">"
"<div class=\"meta\"><h2 id=\"ttl\">Pronto para tocar</h2><p id=\"artst\">Escolha uma música ou transmita do celular</p>"
"<span class=\"srcbadge\" id=\"srcb\">WI-FI PRONTO</span></div></div>"
"<div class=\"prog\"><div class=\"bar\"><div class=\"fill\" id=\"pfill\"></div></div>"
"<div class=\"times\"><span id=\"tpos\">00:00</span><span id=\"tdur\">00:00</span></div></div>"
"<div class=\"ctrl\">"
"<button class=\"btn sm\" onclick=\"cmd('seek_rel',-10)\">-10s</button>"
"<button class=\"btn\" onclick=\"cmd('prev')\">⏮</button>"
"<button class=\"btn big\" id=\"bplay\" onclick=\"cmd('play_pause')\">▶</button>"
"<button class=\"btn\" onclick=\"cmd('next')\">⏭</button>"
"<button class=\"btn sm\" onclick=\"cmd('seek_rel',10)\">+10s</button>"
"</div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut)\">Vol</span>"
"<input type=\"range\" id=\"vol\" min=\"0\" max=\"100\" value=\"85\" oninput=\"setVol(this.value)\">"
"<span id=\"volv\" style=\"font-size:12px;width:36px;text-align:right\">85%</span></div>"
"<div class=\"row\" style=\"justify-content:space-between\">"
"<button class=\"btn sm\" id=\"bshuf\" onclick=\"cmd('toggle_shuffle')\">Aleatório</button>"
"<button class=\"btn sm\" id=\"brep\" onclick=\"cmd('cycle_repeat')\">Repetir</button>"
"<button class=\"btn sm\" id=\"blay\" onclick=\"cmd('cycle_layout')\">Visual</button>"
"<button class=\"btn sm\" onclick=\"cmd('stop')\">Parar</button>"
"</div></div>"
"<div class=\"card\"><b style=\"font-size:13px\">Equalizador (12 Perfis)</b><div class=\"eqgrid\" id=\"eqg\"></div></div>"
"</section>"

"<section id=\"t1\" class=\"tab\">"
"<div class=\"card\"><b style=\"font-size:14px\">Transmitir Músicas do Celular (Wi-Fi)</b>"
"<p class=\"hint\">Selecione uma ou várias músicas do celular (MP3, FLAC, WAV, OGG, M4A/AAC) para tocar direto na TV do Xbox 360, sem Bluetooth.</p>"
"<input type=\"file\" id=\"castf\" accept=\"audio/*,.mp3,.flac,.wav,.ogg,.m4a,.aac,.mp4\" multiple style=\"margin-top:10px;width:100%\">"
"<label class=\"chk\"><input type=\"checkbox\" id=\"castsave\"> Também salvar cópia no USB do Xbox</label>"
"<div class=\"row\"><button class=\"btn full\" onclick=\"startCast()\">Transmitir para o Xbox 360</button></div>"
"<div class=\"msg\" id=\"castmsg\"></div>"
"<div class=\"list\" id=\"castq\"></div></div>"

"<div class=\"card\"><b style=\"font-size:14px\">Tocar Rádio Online / Link HTTP</b>"
"<input type=\"text\" id=\"surl\" placeholder=\"http://... (MP3, WAV, FLAC, Icecast/Shoutcast)\">"
"<input type=\"text\" id=\"sttl\" placeholder=\"Nome da rádio ou faixa (opcional)\">"
"<div class=\"row\"><button class=\"btn full\" onclick=\"playUrl()\">Tocar Stream no Xbox</button></div>"
"<div class=\"msg\" id=\"urlmsg\"></div></div>"

"<div class=\"card\"><b style=\"font-size:14px\">Áudio ao Vivo de Apps (YouTube / Spotify) via DLNA</b>"
"<p class=\"hint\">Este Xbox 360 já anuncia na rede Wi-Fi como <b>Celestrino 360 (Xbox 360)</b> (DLNA/UPnP).<br>"
"• No Android, instale <b>AirMusic</b> ou <b>BubbleUPnP</b> e selecione <b>Celestrino 360 (Xbox 360)</b> para mandar áudio ao vivo do <b>YouTube</b> e outros apps.<br>"
"• <i>Aviso:</i> apps com proteção DRM (como Spotify) podem bloquear captura no Android sem root; para MP3/FLAC/WAV/M4A locais use o botão acima.<br>"
"• 100% Wi-Fi — não interfere no Rádio 360 nem na Nexus Play.</p></div>"
"</section>"

"<section id=\"t2\" class=\"tab\">"
"<div class=\"card\"><div style=\"display:flex;justify-content:space-between;align-items:center\">"
"<b style=\"font-size:14px\" id=\"plhdr\">Playlists do Xbox 360</b>"
"<button class=\"btn sm\" onclick=\"loadPlaylists()\">Atualizar</button></div>"
"<div class=\"list\" id=\"pllist\"></div></div>"
"<div class=\"card\"><div style=\"display:flex;justify-content:space-between;align-items:center\">"
"<b style=\"font-size:14px\">Explorar Arquivos no USB / HDD</b>"
"<button class=\"btn sm\" onclick=\"loadFiles('')\">Raiz</button></div>"
"<div class=\"msg\" id=\"fcur\"></div>"
"<div class=\"list\" id=\"flist\"></div></div>"
"</section>"

"<section id=\"t3\" class=\"tab\">"
"<div class=\"card\"><b style=\"font-size:14px\">Enviar Músicas para o Xbox (1 Toque)</b>"
"<p class=\"hint\">Escolha o pendrive/HD e a pasta de destino, selecione seus MP3/FLAC/WAV/OGG e envie sem precisar configurar FTP.</p>"
"<select id=\"udrv\"></select>"
"<input type=\"text\" id=\"udir\" value=\"Musicas_Celular\" placeholder=\"Pasta destino (ex: Musicas_Celular)\">"
"<input type=\"file\" id=\"uf\" accept=\".mp3,.flac,.wav,.ogg,audio/*\" multiple style=\"margin-top:10px;width:100%\">"
"<div class=\"row\"><button class=\"btn full\" onclick=\"uploadSongs()\">Enviar para o Xbox</button></div>"
"<div class=\"msg\" id=\"umsg\"></div></div>"

"<div class=\"card\"><b style=\"font-size:14px\">Enviar Capa da Música Atual (JPG / PNG)</b>"
"<p class=\"hint\">A capa aparece na TV do Xbox 360 na hora!</p>"
"<input type=\"file\" id=\"cf\" accept=\"image/jpeg,image/png,.jpg,.jpeg,.png\" style=\"margin-top:10px;width:100%\">"
"<label class=\"chk\"><input type=\"checkbox\" id=\"cfolder\"> Aplicar capa na pasta/álbum inteiro</label>"
"<div class=\"row\"><button class=\"btn full\" onclick=\"uploadCover()\">Enviar e Aplicar Capa</button></div>"
"<div class=\"msg\" id=\"cmsg\"></div></div>"
"</section>"

"<section id=\"t4\" class=\"tab\">"
"<div class=\"card\">"
"<div style=\"display:flex;justify-content:space-between;align-items:center;gap:8px\">"
"<b style=\"font-size:15px\">Microfone Karaokê (Ao Vivo)</b>"
"<button class=\"btn sm\" onclick=\"openKaraokeTv()\">Abrir na TV</button></div>"
"<p class=\"hint\">Cante usando o celular como microfone! Abra esta aba em ate 4 celulares para cantar juntos, cada um com seu volume na Mesa de Som. Sua voz sai misturada com a música na TV do Xbox 360 pelo Wi-Fi.</p>"
"<div class=\"row\"><button class=\"btn full\" id=\"bmic\" onclick=\"toggleMic()\">Ligar Microfone no Xbox</button></div>"
"<div class=\"vubar\"><div class=\"vufill\" id=\"vufill\"></div></div>"
"<div class=\"msg\" id=\"micmsg\">Microfone desligado.</div>"
"<div class=\"diag\" id=\"micdiag\">Diagnóstico: aguardando ligar microfone.</div>"
"<div class=\"msg\" id=\"heatmsg\"></div>"
"<label class=\"chk\"><input type=\"checkbox\" id=\"kfilt\"> Filtro anti-ruído do celular (desligado = menor atraso e voz mais limpa)</label>"
"<p class=\"hint\"><b>Dica:</b> conexão WebSocket de baixa latência (~60–120 ms em Wi-Fi bom). Para evitar microfonia (apito), fique a pelo menos <b>1,5 m</b> da TV/caixa de som e não aponte o celular para o alto-falante.</p>"
"<details class=\"guide\" id=\"micguide\"><summary>Como liberar o microfone no Chrome Android (1 vez só)</summary>"
"<p class=\"hint\">O Chrome exige liberar este IP local (HTTP) uma única vez para usar o microfone:</p>"
"<p class=\"hint\"><b>1.</b> Copie e abra no Chrome:</p>"
"<div class=\"codebox\" id=\"flagtxt\">chrome://flags/#unsafely-treat-insecure-origin-as-secure</div>"
"<div class=\"row\"><button class=\"btn sm\" onclick=\"copyTxt('flagtxt','Flag copiada! Cole na barra de endereço do Chrome.')\">Copiar link da flag</button></div>"
"<p class=\"hint\"><b>2.</b> Mude para <b>Enabled</b> e cole no campo de texto o endereço abaixo:</p>"
"<div class=\"codebox\" id=\"origtxt\"></div>"
"<div class=\"row\"><button class=\"btn sm\" onclick=\"copyTxt('origtxt','Endereço copiado! Cole dentro da flag e clique em Relaunch.')\">Copiar endereço do Xbox</button></div>"
"<p class=\"hint\"><b>3.</b> Toque em <b>Relaunch</b> (reiniciar Chrome), volte aqui e toque em <b>Ligar Microfone</b>!</p>"
"</details></div>"

"<div class=\"card\"><b style=\"font-size:14px\">Mesa de Som Karaokê</b>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Voz (Mic)</span>"
"<input type=\"range\" id=\"kmic\" min=\"0\" max=\"180\" value=\"100\" oninput=\"setKMic(this.value)\">"
"<span id=\"kmicv\" style=\"font-size:12px;width:42px;text-align:right\">100%</span></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Celular 2</span><input type=\"range\" id=\"kmic2\" min=\"0\" max=\"180\" value=\"100\" oninput=\"setKMicChan(1,this.value)\"><span id=\"kmic2v\" style=\"font-size:12px;width:42px;text-align:right\">100%</span></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Celular 3</span><input type=\"range\" id=\"kmic3\" min=\"0\" max=\"180\" value=\"100\" oninput=\"setKMicChan(2,this.value)\"><span id=\"kmic3v\" style=\"font-size:12px;width:42px;text-align:right\">100%</span></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Celular 4</span><input type=\"range\" id=\"kmic4\" min=\"0\" max=\"180\" value=\"100\" oninput=\"setKMicChan(3,this.value)\"><span id=\"kmic4v\" style=\"font-size:12px;width:42px;text-align:right\">100%</span></div>"
"<div class=\"msg\" id=\"mcstat\">Ate 4 celulares cantando juntos: abra esta aba em cada celular e toque em Ligar Microfone em cada um.</div>"
"<div class=\"msg\" id=\"mcmeslot\">Este celular: microfone 1 de 4.</div>"
"<div class=\"row\"><span class=\"hint\" id=\"mc0st\">Celular 1 livre</span><span class=\"hint\" id=\"mc1st\">Celular 2 livre</span></div>"
"<div class=\"row\"><span class=\"hint\" id=\"mc2st\">Celular 3 livre</span><span class=\"hint\" id=\"mc3st\">Celular 4 livre</span></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Música</span>"
"<input type=\"range\" id=\"kmus\" min=\"0\" max=\"100\" value=\"80\" oninput=\"setKMus(this.value)\">"
"<span id=\"kmusv\" style=\"font-size:12px;width:42px;text-align:right\">80%</span></div>"
"<p class=\"hint\" style=\"margin-top:10px\"><b>Redução de Voz Original</b> (faixas estéreo, mantém os graves):</p>"
"<div class=\"seg\">"
"<button class=\"eqb\" id=\"vc0\" onclick=\"setKCfg({vcut:0})\">Desligado</button>"
"<button class=\"eqb\" id=\"vc1\" onclick=\"setKCfg({vcut:1})\">Suave</button>"
"<button class=\"eqb\" id=\"vc2\" onclick=\"setKCfg({vcut:2})\">Forte</button></div>"
"<p class=\"hint\" style=\"margin-top:10px\"><b>Eco / Reverb na Voz:</b></p>"
"<div class=\"seg4\">"
"<button class=\"eqb\" id=\"ec0\" onclick=\"setKCfg({echo:0})\">Off</button>"
"<button class=\"eqb\" id=\"ec1\" onclick=\"setKCfg({echo:1})\">Suave</button>"
"<button class=\"eqb\" id=\"ec2\" onclick=\"setKCfg({echo:2})\">Médio</button>"
"<button class=\"eqb\" id=\"ec3\" onclick=\"setKCfg({echo:3})\">Palco</button></div>"
"<p class=\"hint\" style=\"margin-top:14px\"><b>Acompanhamento pelo Microfone</b> (v1.6.4): na TV, o pulso da tela segue o ritmo da música <b>e</b> a sua voz; enquanto você canta, a música baixa sozinha (suave, sem estalos) e volta ao volume normal quando você para.</p>"
"<div class=\"row\"><button class=\"btn sm\" id=\"kacc\" style=\"flex:1\" onclick=\"setKAcc()\">Acompanhamento: Ligado</button>"
"<button class=\"btn sm\" id=\"kduck\" style=\"flex:1\" onclick=\"setKDuck()\">Baixar música ao cantar: Ligado</button></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Intensidade</span>"
"<input type=\"range\" id=\"kduckv\" min=\"0\" max=\"100\" value=\"50\" oninput=\"setKDuckDepth(this.value)\">"
"<span id=\"kduckvv\" style=\"font-size:12px;width:42px;text-align:right\">50%</span></div>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Sensibilidade</span>"
"<input type=\"range\" id=\"ksens\" min=\"0\" max=\"100\" value=\"50\" oninput=\"setKSens(this.value)\">"
"<span id=\"ksensv\" style=\"font-size:12px;width:42px;text-align:right\">50%</span></div>"
"<p class=\"hint\">Intensidade 50% ≈ música -6 dB cantando. Sensibilidade maior = baixa a música com voz mais baixa. Pelo controle: <b>LB+RB</b> liga/desliga o acompanhamento.</p></div>"
"<div class=\"card\"><b style=\"font-size:14px\">Sincronia Música × Voz (v1.6.4)</b>"
"<p class=\"hint\" style=\"margin-top:8px\">Ajusta a música em relação à sua voz para cantar certinho. <b>Positivo (+)</b> = música atrasada (espera a voz, compensa o atraso do Wi-Fi/DLNA). <b>Negativo (−)</b> = música adiantada. Faixa −2000 a +2000 ms, padrão 0 ms. A letra sincronizada e o pulso da batida acompanham a música deslocada.</p>"
"<div class=\"row\"><span style=\"font-size:12px;color:var(--mut);width:78px\">Atraso</span>"
"<input type=\"range\" id=\"kmshift\" min=\"-2000\" max=\"2000\" step=\"25\" value=\"0\" oninput=\"setKShift(this.value)\">"
"<span id=\"kmshiftv\" style=\"font-size:12px;width:52px;text-align:right\">0 ms</span></div>"
"<div class=\"row\"><button class=\"btn sm\" style=\"flex:1\" onclick=\"setKShiftStep(-100)\">−100 ms (adiantar)</button>"
"<button class=\"btn sm\" style=\"flex:1\" onclick=\"setKShiftStep(100)\">+100 ms (atrasar)</button>"
"<button class=\"btn sm\" style=\"flex:1\" onclick=\"setKShift(0)\">Zerar (0 ms)</button></div>"
"<p class=\"hint\">Cante e ajuste de ouvido até a batida cair junto com a sua voz. Pelo controle: <b>LB + D-Pad Esq/Dir</b> ajusta −/+100 ms.</p></div>"

"<div class=\"card\"><div style=\"display:flex;justify-content:space-between;align-items:center\">"
"<b style=\"font-size:14px\">Letra da Música na TV</b>"
"<button class=\"btn sm\" onclick=\"loadLyricsInfo()\">Ler Atual</button></div>"
"<div class=\"msg\" id=\"lyrst\">Nenhuma letra carregada.</div>"
"<input type=\"text\" id=\"lyrq\" placeholder=\"Artista - Nome da música\">"
"<div class=\"row\">"
"<button class=\"btn full\" onclick=\"searchLyricsNet()\">Buscar Letra Sincronizada (Internet)</button></div>"
"<div class=\"row\">"
"<button class=\"btn sm\" style=\"flex:1\" onclick=\"searchLyricsXbox()\">Buscar pelo Xbox</button>"
"<label class=\"btn sm\" style=\"flex:1;text-align:center\">Abrir .LRC/.TXT<input type=\"file\" id=\"lyrf\" accept=\".lrc,.txt,text/plain\" style=\"display:none\" onchange=\"pickLyricsFile(this)\"></label></div>"
"<div class=\"list\" id=\"lyrres\"></div>"
"<textarea id=\"lyrtxt\" placeholder=\"Cole aqui a letra (.lrc sincronizada ou texto simples)...\"></textarea>"
"<div class=\"row\"><button class=\"btn full\" onclick=\"saveLyricsText()\">Aplicar na TV e Salvar no USB</button></div>"
"<div class=\"msg\" id=\"lyrmsg\"></div></div>"
"</section>"

"</div>"
"<nav class=\"nav\">"
"<button class=\"on\" id=\"nv0\" onclick=\"sw(0,this)\">Controle</button>"
"<button id=\"nv1\" onclick=\"sw(1,this)\">Transmitir</button>"
"<button id=\"nv2\" onclick=\"sw(2,this)\">Playlists</button>"
"<button id=\"nv3\" onclick=\"sw(3,this)\">Enviar</button>"
"<button id=\"nv4\" onclick=\"sw(4,this)\">Karaokê</button>"
"</nav>"
"<script>"
"let LANG=(localStorage.getItem('wave360lang')==='en')?'en':'pt';"
"const EQPT=['Normal','Grave Forte','Sub-Grave','Pop','Rock','Funk / Trap','Sertanejo','Eletrônica','Hip-Hop','Vocal','Acústico','Noturno'];"
"const EQEN=['Normal','Heavy Bass','Sub-Bass','Pop','Rock','Funk / Trap','Sertanejo','Electronic','Hip-Hop','Vocal','Acoustic','Night'];"
"const REPPT=['Repetir: Off','Repetir: Lista','Repetir: 1'];"
"const REPEN=['Repeat: Off','Repeat: All','Repeat: 1'];"
"const LAYPT=['Clássico','Capa de Fundo','Capa Destaque','Karaokê','Compacto','Capa Gigante'];"
"const LAYEN=['Classic','Wallpaper Cover','Cover Highlight','Karaoke','Compact','Giant Cover'];"
"function EQS(){return LANG==='en'?EQEN:EQPT;}"
"function REPS(){return LANG==='en'?REPEN:REPPT;}"
"function LAYS(){return LANG==='en'?LAYEN:LAYPT;}"
"const LANGS={pt:{ready:'Pronto para tocar',pick:'Escolha uma música ou transmita do celular',live:'AO VIVO',conn:'Conectando...',reconn:'Reconectando...',shuffle:'Aleatório',repeat:'Repetir',layout:'Visual',stop:'Parar',eq:'Equalizador (12 Perfis)',castT:'Transmitir Músicas do Celular (Wi-Fi)',castBtn:'Transmitir para o Xbox 360',radioT:'Tocar Rádio Online / Link HTTP',radioBtn:'Tocar Stream no Xbox',dlnaT:'Áudio ao Vivo de Apps (YouTube / Spotify) via DLNA',plT:'Playlists do Xbox 360',refresh:'Atualizar',filesT:'Explorar Arquivos no USB / HDD',root:'Raiz',sendT:'Enviar Músicas para o Xbox (1 Toque)',sendBtn:'Enviar para o Xbox',coverT:'Enviar Capa da Música Atual (JPG / PNG)',coverBtn:'Enviar e Aplicar Capa',micT:'Microfone Karaokê (Ao Vivo)',openTv:'Abrir na TV',micOnB:'Ligar Microfone no Xbox',micOffB:'Desligar Microfone',micOff:'Microfone desligado.',mixerT:'Mesa de Som Karaokê',voice:'Voz (Mic)',music:'Música',vcut:'Redução de Voz Original',off:'Desligado',soft:'Suave',strong:'Forte',echo:'Eco / Reverb na Voz:',medium:'Médio',stage:'Palco',intens:'Intensidade',sens:'Sensibilidade',syncT:'Sincronia Música × Voz (v1.6.4)',delay:'Atraso',zero:'Zerar (0 ms)',lyrT:'Letra da Música na TV',readCur:'Ler Atual',searchNet:'Buscar Letra Sincronizada (Internet)',searchXbox:'Buscar pelo Xbox',openLrc:'Abrir .LRC/.TXT',applyLyr:'Aplicar na TV e Salvar no USB',nav0:'Controle',nav1:'Transmitir',nav2:'Playlists',nav3:'Enviar',nav4:'Karaokê',heat1:'Console esquentando — considere pausar em breve',heat2:'Console MUITO quente — pause a música e deixe esfriar para não desligar o Xbox',heatT:'tempo intenso',noLyr:'Sem letra para esta faixa.',seekLyr:'Buscando letra online...',synced:'Sincronizada (.LRC)',plain:'Texto simples',lines:'linhas',accOn:'Acompanhamento: Ligado',accOff:'Acompanhamento: Desligado',duckOn:'Baixar música ao cantar: Ligado',duckOff:'Baixar música ao cantar: Desligado',free:'livre',live:'AO VIVO',thisPhone:'Este celular: microfone',of4:'de 4',tracks:'faixas'},en:{ready:'Ready to play',pick:'Pick a song or cast from your phone',live:'LIVE',conn:'Connecting...',reconn:'Reconnecting...',shuffle:'Shuffle',repeat:'Repeat',layout:'Layout',stop:'Stop',eq:'Equalizer (12 Presets)',castT:'Cast Songs from Your Phone (Wi-Fi)',castBtn:'Cast to Xbox 360',radioT:'Play Online Radio / HTTP Link',radioBtn:'Play Stream on Xbox',dlnaT:'Live App Audio (YouTube / Spotify) via DLNA',plT:'Xbox 360 Playlists',refresh:'Refresh',filesT:'Browse Files on USB / HDD',root:'Root',sendT:'Send Songs to Xbox (1 Tap)',sendBtn:'Send to Xbox',coverT:'Send Current Song Cover (JPG / PNG)',coverBtn:'Send and Apply Cover',micT:'Karaoke Microphone (Live)',openTv:'Open on TV',micOnB:'Turn Microphone On',micOffB:'Turn Microphone Off',micOff:'Microphone off.',mixerT:'Karaoke Mixer',voice:'Voice (Mic)',music:'Music',vcut:'Reduce Original Vocal',off:'Off',soft:'Soft',strong:'Strong',echo:'Echo / Reverb on Voice:',medium:'Medium',stage:'Stage',intens:'Intensity',sens:'Sensitivity',syncT:'Music × Voice Sync (v1.6.4)',delay:'Delay',zero:'Reset (0 ms)',lyrT:'Song Lyrics on TV',readCur:'Load Current',searchNet:'Search Synced Lyrics (Internet)',searchXbox:'Search via Xbox',openLrc:'Open .LRC/.TXT',applyLyr:'Apply on TV and Save to USB',nav0:'Remote',nav1:'Cast',nav2:'Playlists',nav3:'Send',nav4:'Karaoke',heat1:'Console warming up — consider pausing soon',heat2:'Console VERY hot — pause the music and let it cool to avoid Xbox shutdown',heatT:'intense time',noLyr:'No lyrics for this track.',seekLyr:'Fetching lyrics online...',synced:'Synced (.LRC)',plain:'Plain text',lines:'lines',accOn:'Accompaniment: On',accOff:'Accompaniment: Off',duckOn:'Duck music while singing: On',duckOff:'Duck music while singing: Off',free:'free',live:'LIVE',thisPhone:'This phone: microphone',of4:'of 4',tracks:'tracks'}};"
"function T(k){return (LANGS[LANG]&&LANGS[LANG][k])||LANGS.pt[k]||k;}"
"let lastHeatLvl=0;"
"function toggleLang(){LANG=(LANG==='en')?'pt':'en';localStorage.setItem('wave360lang',LANG);applyLang();cmd('set_lang',LANG==='en'?1:0);}"
"function applyLang(){const b=document.getElementById('blang');if(b)b.textContent=(LANG==='en')?'PT':'EN';"
"const set=(id,txt)=>{const e=document.getElementById(id);if(e)e.textContent=txt;};"
"set('nv0',T('nav0'));set('nv1',T('nav1'));set('nv2',T('nav2'));set('nv3',T('nv3'));set('nv4',T('nv4'));"
"set('bshuf',T('shuffle'));set('blay',T('layout'));const bst=document.querySelector('#t0 .btn.sm[onclick*=stop]');if(bst)bst.textContent=T('stop');"
"const eqh=document.querySelector('#t0 .card:nth-child(2) b');if(eqh)eqh.textContent=T('eq');"
"const eg=document.getElementById('eqg');if(eg){eg.innerHTML='';EQS().forEach((n,i)=>{const bb=document.createElement('button');bb.className='eqb';bb.textContent=n;bb.onclick=()=>cmd('set_eq',i);eg.appendChild(bb);});}"
"set('vc0',T('off'));set('vc1',T('soft'));set('vc2',T('strong'));set('ec1',T('soft'));set('ec2',T('medium'));set('ec3',T('stage'));"
"const mb=document.getElementById('bmic');if(mb&&!micOn)mb.textContent=T('micOnB');"
"poll();}"
"let lastGen=-1,lastFin=0,castQueue=[],castIdx=-1,liveStop=false,volTimer=null,drivesLoaded=false;"
"let micOn=false,micCtx=null,micStream=null,micSrc=null,micNode=null,micWs=null,lastVuMs=0,pollBusy=false,pollTimer=null,kTimer=null,lastLyrTrack='';"
"let micCapMode='',micTransport='WebSocket',micChan=0,micSentTotal=0,micSentWin=0,micSentRate=0,micAckTotal=0,micAckWin=0,micAckRate=0,micLastStatusPkts=-1,micXboxLive=false;"
"let micWatch1=null,micWatch2=null,micDiagTimer=null,micHttpChunks=[],micHttpSamples=0,micHttpInFlight=0;"
"document.getElementById('origtxt').textContent=location.origin;"
"if(!navigator.mediaDevices||!navigator.mediaDevices.getUserMedia){document.getElementById('micguide').open=true;}"
"function sw(n,b){document.querySelectorAll('.tab').forEach((e,i)=>e.classList.toggle('on',i===n));"
"document.querySelectorAll('.nav button').forEach(e=>e.classList.remove('on'));b.classList.add('on');"
"if(n===2){loadPlaylists();loadFiles('');}if(n===4){loadLyricsInfo();}}"
"function fmt(s){s=Math.max(0,Math.floor(s||0));const m=Math.floor(s/60),r=s%60;return String(m).padStart(2,'0')+':'+String(r).padStart(2,'0');}"
"const eqg=document.getElementById('eqg');EQS().forEach((n,i)=>{const b=document.createElement('button');b.className='eqb';b.textContent=n;b.onclick=()=>cmd('set_eq',i);eqg.appendChild(b);});"
"applyLang();"
"async function cmd(a,v,v2){let q='a='+encodeURIComponent(a);if(v!==undefined)q+='&v='+encodeURIComponent(v);if(v2!==undefined)q+='&v2='+encodeURIComponent(v2);await fetch('/api/cmd?'+q,{method:'POST'});poll();}"
"function setVol(v){document.getElementById('volv').textContent=v+'%';clearTimeout(volTimer);volTimer=setTimeout(()=>cmd('set_vol',v),80);}"
"function schedPoll(){clearTimeout(pollTimer);pollTimer=setTimeout(poll,lastHeatLvl>=2?5000:(micOn?2500:1100));}"
"async function poll(){if(pollBusy){schedPoll();return;}pollBusy=true;try{const r=await fetch('/api/status');const s=await r.json();"
"document.getElementById('pill').textContent=s.dlna?'Wi-Fi • DLNA OK':'Wi-Fi OK';"
"document.getElementById('ttl').textContent=s.title||T('ready');"
"document.getElementById('artst').textContent=s.artist||'Celestrino 360';"
"document.getElementById('srcb').textContent=(s.source||'WI-FI')+(s.fmt?' • '+s.fmt:'');"
"document.getElementById('bplay').textContent=s.state==='playing'?'⏸':'▶';"
"document.getElementById('tpos').textContent=fmt(s.pos);"
"document.getElementById('tdur').textContent=s.live?T('live'):fmt(s.dur);"
"const pct=(!s.live&&s.dur>0)?Math.min(100,(s.pos/s.dur)*100):(s.state==='playing'?100:0);"
"document.getElementById('pfill').style.width=pct.toFixed(1)+'%';"
"if(document.activeElement!==document.getElementById('vol')){document.getElementById('vol').value=s.vol;document.getElementById('volv').textContent=s.vol+'%';}"
"document.getElementById('bshuf').classList.toggle('on',!!s.shuffle);"
"document.getElementById('brep').textContent=REPS()[s.repeat||0];document.getElementById('brep').classList.toggle('on',(s.repeat||0)>0);"
"document.getElementById('blay').textContent=LAYS()[s.layout||0];"
"if(s.lang!==undefined){const want=s.lang?'en':'pt';if(want!==LANG){LANG=want;localStorage.setItem('wave360lang',LANG);const bl=document.getElementById('blang');if(bl)bl.textContent=(LANG==='en')?'PT':'EN';}}"
"if(s.heat_lvl!==undefined){lastHeatLvl=s.heat_lvl;const hm=document.getElementById('heatmsg');if(hm){if(s.heat_lvl>=2){hm.textContent=T('heat2')+' ('+fmt(s.heat||0)+' '+T('heatT')+')';}else if(s.heat_lvl>=1){hm.textContent=T('heat1')+' ('+fmt(s.heat||0)+' '+T('heatT')+')';}else{hm.textContent='';}}}"
"document.querySelectorAll('.eqb').forEach((e,i)=>e.classList.toggle('on',i===s.eq));"
"if(s.meta_gen!==lastGen){lastGen=s.meta_gen;const img=document.getElementById('art');img.src=s.has_art?('/api/art.bmp?g='+s.meta_gen):'data:image/svg+xml;utf8,<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 64 64\"><rect width=\"64\" height=\"64\" fill=\"%23162238\"/><text x=\"32\" y=\"39\" fill=\"%231ee06b\" font-size=\"24\" text-anchor=\"middle\">♪</text></svg>';}"
"if(!drivesLoaded&&s.drives&&s.drives.length){drivesLoaded=true;const sel=document.getElementById('udrv');sel.innerHTML='';s.drives.forEach((d,i)=>{const o=document.createElement('option');o.value=i;o.textContent=d;sel.appendChild(o);});}"
"if(s.fin_seq&&s.fin_seq!==lastFin){const prev=lastFin;lastFin=s.fin_seq;if(prev>0&&castIdx>=0&&castIdx+1<castQueue.length){castIdx++;castOne(castIdx);}}"
"if(document.activeElement!==document.getElementById('kmic')&&s.kmic!==undefined){document.getElementById('kmic').value=s.kmic;document.getElementById('kmicv').textContent=s.kmic+'%';}"
"if(document.activeElement!==document.getElementById('kmus')&&s.kmusic!==undefined){document.getElementById('kmus').value=s.kmusic;document.getElementById('kmusv').textContent=s.kmusic+'%';}"
"if(s.vcut!==undefined){for(let i=0;i<3;i++)document.getElementById('vc'+i).classList.toggle('on',i===s.vcut);}"
"if(s.echo!==undefined){for(let i=0;i<4;i++)document.getElementById('ec'+i).classList.toggle('on',i===s.echo);}"
"if(s.kacc!==undefined){kAccOn=!!s.kacc;document.getElementById('kacc').textContent=s.kacc?T('accOn'):T('accOff');document.getElementById('kacc').classList.toggle('danger',!s.kacc);}"
"if(s.kduck!==undefined){kDuckOn=!!s.kduck;document.getElementById('kduck').textContent=s.kduck?T('duckOn'):T('duckOff');document.getElementById('kduck').classList.toggle('danger',!s.kduck);}"
"if(document.activeElement!==document.getElementById('kduckv')&&s.kduck_depth!==undefined){document.getElementById('kduckv').value=s.kduck_depth;document.getElementById('kduckvv').textContent=s.kduck_depth+'%';}"
"if(document.activeElement!==document.getElementById('ksens')&&s.ksens!==undefined){document.getElementById('ksens').value=s.ksens;document.getElementById('ksensv').textContent=s.ksens+'%';}"
"if(s.kshift!==undefined){kShiftMs=s.kshift;const ksh=document.getElementById('kmshift');if(document.activeElement!==ksh)ksh.value=s.kshift;document.getElementById('kmshiftv').textContent=fmtShift(s.kshift);}"
"if(s.mch){for(let c=0;c<4;c++){const m=s.mch[c];const st=document.getElementById('mc'+c+'st');if(st&&m)st.textContent='Celular '+(c+1)+(m.on?' '+T('live'):' '+T('free'));}for(let c=1;c<4;c++){const sl=document.getElementById('kmic'+(c+1));const mm=s.mch[c];if(sl&&mm&&document.activeElement!==sl){sl.value=mm.vol;document.getElementById('kmic'+(c+1)+'v').textContent=mm.vol+'%';}}const me=document.getElementById('mcmeslot');if(me)me.textContent=T('thisPhone')+' '+(micChan+1)+' '+T('of4');}"
"if(!micOn&&s.mic_lvl!==undefined){document.getElementById('vufill').style.width=Math.min(100,s.mic_lvl)+'%';}"
"if(s.mic_pkts!==undefined){if(micOn&&micLastStatusPkts>=0&&s.mic_pkts>micLastStatusPkts){const d=s.mic_pkts-micLastStatusPkts;if(micTransport==='HTTP'){micAckTotal+=d;micAckWin+=d;}micXboxLive=true;}micLastStatusPkts=s.mic_pkts;if(micOn&&s.mic_on)micXboxLive=true;}"
"const trk=(s.artist&&s.artist!=='Artista Desconhecido'?s.artist+' - ':'')+(s.title||'');"
"if(trk&&trk!==lastLyrTrack){lastLyrTrack=trk;const q=document.getElementById('lyrq');if(document.activeElement!==q)q.value=trk;}"
"if(s.lyr_st!==undefined){const st=document.getElementById('lyrst');"
"st.textContent=s.lyr_cnt>0?((s.lyr_sync?T('synced'):T('plain'))+' • '+s.lyr_cnt+' '+T('lines')+' ('+(s.lyr_src||'USB')+')'):(s.lyr_st===1?T('seekLyr'):T('noLyr'));}"
"}catch(e){document.getElementById('pill').textContent=T('reconn');}finally{pollBusy=false;schedPoll();}}"
"function renderCastQ(){const box=document.getElementById('castq');box.innerHTML='';castQueue.forEach((f,i)=>{const d=document.createElement('div');d.className='item';d.innerHTML='<span>'+(i===castIdx?'▶ ':'')+f.name+'</span><small>'+(f.size/1048576).toFixed(1)+' MB</small>';d.onclick=()=>{castIdx=i;castOne(i);};box.appendChild(d);});}"
"function startCast(){const fl=document.getElementById('castf').files;if(!fl.length){document.getElementById('castmsg').textContent='Selecione pelo menos 1 áudio.';return;}castQueue=Array.from(fl);castIdx=0;renderCastQ();castOne(0);}"
"async function castOne(i){liveStop=true;const f=castQueue[i];if(!f)return;renderCastQ();const msg=document.getElementById('castmsg');"
"const nm=f.name.toLowerCase();const native=(nm.endsWith('.mp3')||nm.endsWith('.flac')||nm.endsWith('.wav')||nm.endsWith('.ogg'));"
"if(native&&f.size<=24*1024*1024){msg.textContent='Enviando para o Xbox 360: '+f.name+'...';"
"const save=document.getElementById('castsave').checked?'1':'0';"
"const r=await fetch('/api/cast?name='+encodeURIComponent(f.name)+'&save='+save,{method:'POST',body:f});"
"const j=await r.json();msg.textContent=j.ok?('Tocando no Xbox: '+f.name):('Erro: '+(j.err||'falha'));poll();return;}"
"msg.textContent='Decodificando '+f.name+' no celular para stream ao vivo...';"
"try{const ab=await f.arrayBuffer();const ctx=new(window.AudioContext||window.webkitAudioContext)();const dec=await ctx.decodeAudioData(ab);"
"const sr=dec.sampleRate,len=dec.length,ch0=dec.getChannelData(0),ch1=dec.numberOfChannels>1?dec.getChannelData(1):ch0;"
"liveStop=false;await fetch('/api/live/start?name='+encodeURIComponent(f.name)+'&rate='+sr,{method:'POST'});"
"msg.textContent='Transmitindo ao vivo: '+f.name;const step=sr*2;"
"for(let off=0;off<len&&!liveStop;off+=step){const n=Math.min(step,len-off);const pcm=new Int16Array(n*2);"
"for(let k=0;k<n;k++){let l=Math.max(-1,Math.min(1,ch0[off+k])),r=Math.max(-1,Math.min(1,ch1[off+k]));pcm[k*2]=l*32767;pcm[k*2+1]=r*32767;}"
"const rs=await fetch('/api/live/chunk',{method:'POST',body:pcm.buffer});if(!rs.ok)break;}"
"if(!liveStop){await fetch('/api/live/stop',{method:'POST'});msg.textContent='Concluído: '+f.name;if(castIdx+1<castQueue.length){castIdx++;castOne(castIdx);}}"
"ctx.close();}catch(e){msg.textContent='Formato não suportado pelo navegador: '+e;}}"
"async function playUrl(){const u=document.getElementById('surl').value.trim(),t=document.getElementById('sttl').value.trim(),m=document.getElementById('urlmsg');"
"if(!u.startsWith('http://')){m.textContent='Use um link começando com http://';return;}"
"m.textContent='Conectando stream no Xbox 360...';"
"const r=await fetch('/api/stream_url?url='+encodeURIComponent(u)+'&title='+encodeURIComponent(t),{method:'POST'});"
"const j=await r.json();m.textContent=j.ok?'Stream iniciado no Xbox 360!':('Erro: '+(j.err||'falha'));poll();}"
"async function loadPlaylists(){const r=await fetch('/api/playlists');const j=await r.json();const box=document.getElementById('pllist');"
"document.getElementById('plhdr').textContent='Playlists do Xbox 360';box.innerHTML='';"
"if(!j.items||!j.items.length){box.innerHTML='<p class=\"hint\">Nenhuma playlist criada ainda no Xbox.</p>';return;}"
"j.items.forEach(p=>{const d=document.createElement('div');d.className='item';d.innerHTML='<span>♪ '+p.name+'</span><small>'+p.count+' faixas</small>';"
"d.onclick=()=>openPl(p.idx,p.name);box.appendChild(d);});}"
"async function openPl(idx,name){const r=await fetch('/api/playlist?idx='+idx);const j=await r.json();const box=document.getElementById('pllist');"
"document.getElementById('plhdr').textContent='Playlist: '+name;box.innerHTML='';"
"const bk=document.createElement('div');bk.className='item';bk.innerHTML='<span>← Voltar às Playlists</span><small></small>';bk.onclick=loadPlaylists;box.appendChild(bk);"
"(j.tracks||[]).forEach((t,ti)=>{const d=document.createElement('div');d.className='item';d.innerHTML='<span>'+t.name+'</span><small>Tocar ▶</small>';"
"d.onclick=()=>cmd('play_pl',idx,ti);box.appendChild(d);});}"
"async function loadFiles(dir){const r=await fetch('/api/files?dir='+encodeURIComponent(dir));const j=await r.json();"
"document.getElementById('fcur').textContent=j.dir||'Raiz';const box=document.getElementById('flist');box.innerHTML='';"
"if(j.parent!==undefined&&j.dir){const bk=document.createElement('div');bk.className='item';bk.innerHTML='<span>← Voltar</span><small></small>';bk.onclick=()=>loadFiles(j.parent);box.appendChild(bk);}"
"(j.items||[]).forEach(it=>{const d=document.createElement('div');d.className='item';d.innerHTML='<span>'+(it.dir?'📁 ':'♪ ')+it.name+'</span><small>'+(it.dir?'Abrir':'Tocar')+'</small>';"
"d.onclick=()=>it.dir?loadFiles(it.path):cmd('play_path',it.path);box.appendChild(d);});}"
"async function uploadSongs(){const fl=document.getElementById('uf').files,m=document.getElementById('umsg');if(!fl.length){m.textContent='Escolha as músicas primeiro.';return;}"
"const drv=document.getElementById('udrv').value||0,dir=document.getElementById('udir').value.trim();"
"let ok=0;for(let i=0;i<fl.length;i++){m.textContent='Enviando ('+(i+1)+'/'+fl.length+'): '+fl[i].name+'...';"
"const r=await fetch('/api/upload?drive='+drv+'&dir='+encodeURIComponent(dir)+'&name='+encodeURIComponent(fl[i].name),{method:'POST',body:fl[i]});"
"const j=await r.json();if(j.ok)ok++;}"
"m.textContent=ok+' música(s) enviada(s)! Biblioteca do Xbox atualizada.';}"
"async function uploadCover(){const fl=document.getElementById('cf').files,m=document.getElementById('cmsg');if(!fl.length){m.textContent='Escolha uma imagem JPG ou PNG.';return;}"
"m.textContent='Enviando capa...';const wf=document.getElementById('cfolder').checked?'1':'0';"
"const r=await fetch('/api/upload_cover?folder='+wf+'&name='+encodeURIComponent(fl[0].name),{method:'POST',body:fl[0]});"
"const j=await r.json();m.textContent=j.ok?'Capa aplicada na TV do Xbox!':('Erro: '+(j.err||'toque uma música do USB primeiro'));lastGen=-1;poll();}"
"function copyTxt(id,okm){const t=document.getElementById(id).textContent;const m=document.getElementById('micmsg');"
"if(navigator.clipboard&&navigator.clipboard.writeText){navigator.clipboard.writeText(t).then(()=>m.textContent=okm).catch(()=>fbCopy(t,okm));}else fbCopy(t,okm);}"
"function fbCopy(t,okm){const a=document.createElement('textarea');a.value=t;document.body.appendChild(a);a.select();try{document.execCommand('copy');document.getElementById('micmsg').textContent=okm;}catch(e){}document.body.removeChild(a);}"
"async function setKCfg(o){const p=new URLSearchParams();for(const k in o)p.set(k,o[k]);await fetch('/api/karaoke/config?'+p.toString(),{method:'POST'});poll();}"
"function setKMic(v){document.getElementById('kmicv').textContent=v+'%';clearTimeout(kTimer);kTimer=setTimeout(()=>setKCfg({en:1,micvol:v}),70);}"
"function setKMicChan(n,v){document.getElementById('kmic'+(n+1)+'v').textContent=v+'%';clearTimeout(kTimer);const o={en:1};o['micvol'+n]=v;kTimer=setTimeout(()=>setKCfg(o),70);}"
"function setKMus(v){document.getElementById('kmusv').textContent=v+'%';clearTimeout(kTimer);kTimer=setTimeout(()=>setKCfg({en:1,mvol:v}),70);}"
"let kAccOn=true,kDuckOn=true;"
"function setKAcc(){kAccOn=!kAccOn;document.getElementById('kacc').textContent=kAccOn?'Acompanhamento: Ligado':'Acompanhamento: Desligado';document.getElementById('kacc').classList.toggle('danger',!kAccOn);setKCfg({en:1,acc:kAccOn?1:0});}"
"function setKDuck(){kDuckOn=!kDuckOn;document.getElementById('kduck').textContent=kDuckOn?'Baixar música ao cantar: Ligado':'Baixar música ao cantar: Desligado';document.getElementById('kduck').classList.toggle('danger',!kDuckOn);setKCfg({en:1,duck:kDuckOn?1:0});}"
"function setKDuckDepth(v){document.getElementById('kduckvv').textContent=v+'%';clearTimeout(kTimer);kTimer=setTimeout(()=>setKCfg({en:1,duckdepth:v}),70);}"
"function setKSens(v){document.getElementById('ksensv').textContent=v+'%';clearTimeout(kTimer);kTimer=setTimeout(()=>setKCfg({en:1,sens:v}),70);}"
"let kShiftMs=0;"
"function fmtShift(v){v=parseInt(v,10)||0;return (v>0?'+':'')+v+' ms';}"
"function setKShift(v){v=Math.max(-2000,Math.min(2000,parseInt(v,10)||0));kShiftMs=v;document.getElementById('kmshift').value=v;document.getElementById('kmshiftv').textContent=fmtShift(v);clearTimeout(kTimer);kTimer=setTimeout(()=>setKCfg({en:1,mshift:v}),70);}"
"function setKShiftStep(d){setKShift(kShiftMs+d);}"
"async function openKaraokeTv(){await setKCfg({en:1,ui:1});document.getElementById('micmsg').textContent='Tela do Modo Karaokê aberta na TV do Xbox 360!';}"
"function updVu(vu){const now=performance.now();if(now-lastVuMs>=65){lastVuMs=now;document.getElementById('vufill').style.width=vu+'%';}}"
"function renderMicDiag(){const el=document.getElementById('micdiag');if(!el)return;"
"if(!micOn){el.className='diag';el.textContent='Diagnóstico: microfone desligado.';return;}"
"const live=(micXboxLive||micAckRate>0);"
"el.className=live?'diag':'diag warn';"
"el.innerHTML='Captura: <b>'+(micCapMode||'iniciando')+'</b> · Via: <b>'+micTransport+'</b><br>"
"Celular: <b>'+micSentRate+' pkt/s</b> · Xbox: <b>'+micAckRate+' pkt/s</b> ('+(live?'<b>AO VIVO</b>':'<b>AGUARDANDO</b>')+')';}"
"function switchToHttpFallback(note){if(!micOn||micTransport==='HTTP')return;"
"micTransport='HTTP';micHttpChunks=[];micHttpSamples=0;micHttpInFlight=0;"
"try{if(micWs&&micWs.readyState<=1)micWs.close();}catch(e){}micWs=null;"
"document.getElementById('micmsg').textContent='Microfone AO VIVO ('+micCapMode+' · HTTP fallback)! '+(note||'');"
"renderMicDiag();}"
"function flushMicHttp(outRate){if(!micOn||micHttpInFlight>=1||micHttpSamples<1152)return;"
"const total=micHttpSamples;const merged=new Int16Array(total);let off=0;"
"for(let i=0;i<micHttpChunks.length;i++){merged.set(micHttpChunks[i],off);off+=micHttpChunks[i].length;}"
"micHttpChunks=[];micHttpSamples=0;micHttpInFlight++;micSentTotal++;micSentWin++;"
"fetch('/api/karaoke/mic?sr='+outRate+'&chan='+micChan,{method:'POST',body:merged.buffer}).then(r=>{if(r.ok){micAckTotal++;micAckWin++;micXboxLive=true;}}).catch(()=>{}).finally(()=>{micHttpInFlight=Math.max(0,micHttpInFlight-1);});}"
"function sendMicChunk(ab,vu){updVu(vu);if(!micOn||!ab||ab.byteLength<2)return;"
"if(micTransport==='WebSocket'){if(micWs&&micWs.readyState===1&&micWs.bufferedAmount<4096){micWs.send(ab);micSentTotal++;micSentWin++;}}"
"else{const s16=new Int16Array(ab);micHttpChunks.push(s16);micHttpSamples+=s16.length;"
"if(micHttpSamples>4800){micHttpChunks=[s16];micHttpSamples=s16.length;}flushMicHttp(24000);}}"
"function detachMicNode(){try{if(micNode){micNode.onaudioprocess=null;if(micNode.port)micNode.port.onmessage=null;micNode.disconnect();}}catch(e){}micNode=null;}"
"function attachScriptCapture(bufSz,label){detachMicNode();if(!micOn||!micCtx||!micSrc)return;"
"const outRate=24000,chunkN=384,inRate=micCtx.sampleRate;"
"const proc=micCtx.createScriptProcessor(bufSz,1,1);"
"let step=inRate/outRate,pos=0,prev=0,hasP=false,out=new Int16Array(chunkN),n=0;"
"proc.onaudioprocess=function(ev){const oc=ev.outputBuffer.getChannelData(0);if(oc)oc.fill(0);"
"if(!micOn)return;const ch=ev.inputBuffer.getChannelData(0);const len=ch.length;if(!len)return;"
"let sq=0;for(let i=0;i<len;i++)sq+=ch[i]*ch[i];const vu=Math.min(100,Math.round(Math.sqrt(sq/len)*340));"
"while(pos<len){const k=pos|0,f=pos-k,s1=ch[k],s0=(k===0)?(hasP?prev:s1):ch[k-1];"
"let s=s0+(s1-s0)*f;if(s>1)s=1;else if(s<-1)s=-1;out[n++]=(s*32767)|0;"
"if(n>=chunkN){sendMicChunk(out.buffer,vu);out=new Int16Array(chunkN);n=0;}pos+=step;}"
"prev=ch[len-1];hasP=true;pos-=len;if(pos<0)pos=0;};"
"micSrc.connect(proc);proc.connect(micCtx.destination);micNode=proc;micCapMode=label||'ScriptProc';"
"document.getElementById('micmsg').textContent='Microfone AO VIVO ('+micCapMode+' · '+micTransport+')! Pode cantar!';renderMicDiag();}"
"async function toggleMic(){if(micOn){stopMic();return;}const m=document.getElementById('micmsg');"
"if(!navigator.mediaDevices||!navigator.mediaDevices.getUserMedia){document.getElementById('micguide').open=true;"
"m.textContent='Microfone bloqueado em HTTP. Siga os 3 passos abaixo no Chrome Android (1 vez só).';return;}"
"const AC=window.AudioContext||window.webkitAudioContext;"
"try{micCtx=new AC({latencyHint:'interactive'});}catch(e){micCtx=new AC();}"
"try{micCtx.resume();}catch(e){}"
"try{m.textContent='Conectando microfone de baixa latência...';"
"const useFilt=!!document.getElementById('kfilt').checked;"
"try{micStream=await navigator.mediaDevices.getUserMedia({audio:{echoCancellation:useFilt,noiseSuppression:useFilt,autoGainControl:useFilt,channelCount:1}});}"
"catch(ge){micStream=await navigator.mediaDevices.getUserMedia({audio:true});}"
"try{await micCtx.resume();}catch(e){}"
"const outRate=24000,chunkN=384;"
"micSentTotal=0;micSentWin=0;micSentRate=0;micAckTotal=0;micAckWin=0;micAckRate=0;micXboxLive=false;"
"micHttpChunks=[];micHttpSamples=0;micHttpInFlight=0;micTransport='WebSocket';micChan=0;"
"const wsProto=(location.protocol==='https:')?'wss://':'ws://';"
"try{const ws=new WebSocket(wsProto+location.host+'/ws/karaoke?sr='+outRate);ws.binaryType='arraybuffer';"
"await new Promise((res,rej)=>{const t=setTimeout(()=>rej(new Error('timeout WS')),3500);"
"ws.onopen=()=>{clearTimeout(t);res();};ws.onerror=()=>{clearTimeout(t);rej(new Error('erro WS'));};});"
"micWs=ws;"
"ws.onmessage=ev=>{try{const j=JSON.parse(ev.data);if(j&&typeof j.rx==='number'){const d=Math.max(0,j.rx-micAckTotal);micAckTotal=j.rx;micAckWin+=d;micXboxLive=true;if(typeof j.ch==='number')micChan=j.ch;}}catch(x){}};"
"ws.onclose=()=>{if(micOn&&micTransport==='WebSocket')switchToHttpFallback('reconectado via HTTP');};}"
"catch(wse){micWs=null;micTransport='HTTP';}"
"micSrc=micCtx.createMediaStreamSource(micStream);"
"const inRate=micCtx.sampleRate;"
"micOn=true;"
"let usedWorklet=false;"
"if(micCtx.audioWorklet){try{"
"await micCtx.audioWorklet.addModule('/karaoke-worklet.js?v=162');"
"const wn=new AudioWorkletNode(micCtx,'km',{numberOfInputs:1,numberOfOutputs:1,outputChannelCount:[1],processorOptions:{inRate:inRate,outRate:outRate,chunkN:chunkN}});"
"wn.port.onmessage=e=>{if(e.data&&e.data.ab)sendMicChunk(e.data.ab,e.data.vu||0);};"
"micSrc.connect(wn);wn.connect(micCtx.destination);micNode=wn;micCapMode='AudioWorklet';usedWorklet=true;"
"}catch(we){usedWorklet=false;}}"
"if(!usedWorklet){attachScriptCapture(512,'ScriptProc');}"
"micWatch1=setTimeout(()=>{if(!micOn||micSentTotal>0)return;attachScriptCapture(512,'ScriptProc(auto)');},450);"
"micWatch2=setTimeout(async()=>{if(!micOn||micSentTotal>0)return;"
"try{detachMicNode();try{if(micSrc)micSrc.disconnect();}catch(e){}try{if(micCtx)await micCtx.close();}catch(e){}"
"micCtx=new AC();await micCtx.resume();micSrc=micCtx.createMediaStreamSource(micStream);"
"attachScriptCapture(1024,'ScriptProc(std)');}catch(e){}},1250);"
"micDiagTimer=setInterval(()=>{if(!micOn)return;micSentRate=micSentWin;micSentWin=0;micAckRate=micAckWin;micAckWin=0;"
"if(micTransport==='WebSocket'&&micSentTotal>=40&&micAckTotal===0)switchToHttpFallback('sem resposta WS');"
"renderMicDiag();},1000);"
"schedPoll();renderMicDiag();"
"await setKCfg({en:1,ui:1});"
"const b=document.getElementById('bmic');b.textContent=T('micOffB');b.classList.add('danger');"
"m.textContent='Microfone AO VIVO ('+micCapMode+' · '+micTransport+')! Pode cantar!';}"
"catch(e){document.getElementById('micguide').open=true;m.textContent='Não foi possível abrir o microfone: '+e.message;stopMic();}}"
"function stopMic(reason){const was=micOn;micOn=false;"
"clearTimeout(micWatch1);clearTimeout(micWatch2);clearInterval(micDiagTimer);micWatch1=null;micWatch2=null;micDiagTimer=null;"
"detachMicNode();"
"try{if(micSrc)micSrc.disconnect();}catch(e){}"
"try{if(micCtx)micCtx.close();}catch(e){}"
"try{if(micStream)micStream.getTracks().forEach(t=>t.stop());}catch(e){}"
"try{if(micWs&&micWs.readyState<=1)micWs.close();}catch(e){}"
"micSrc=null;micCtx=null;micStream=null;micWs=null;micCapMode='';micXboxLive=false;micHttpChunks=[];micHttpSamples=0;micHttpInFlight=0;"
"if(was)fetch('/api/karaoke/mic_stop?chan='+micChan,{method:'POST'}).catch(()=>{});"
"const b=document.getElementById('bmic');b.textContent=T('micOnB');b.classList.remove('danger');"
"document.getElementById('vufill').style.width='0%';document.getElementById('micmsg').textContent=reason||T('micOff');renderMicDiag();schedPoll();}"
"async function loadLyricsInfo(){try{const r=await fetch('/api/lyrics');const j=await r.json();"
"document.getElementById('lyrst').textContent=j.status||'Sem letra';"
"if(j.text!==undefined)document.getElementById('lyrtxt').value=j.text;}catch(e){}}"
"async function searchLyricsNet(){const q=document.getElementById('lyrq').value.trim(),box=document.getElementById('lyrres'),m=document.getElementById('lyrmsg');"
"if(!q){m.textContent='Digite o nome da música ou artista.';return;}m.textContent='Buscando letras sincronizadas...';box.innerHTML='';"
"try{const r=await fetch('https://lrclib.net/api/search?q='+encodeURIComponent(q));if(!r.ok)throw new Error('HTTP '+r.status);"
"const arr=await r.json();if(!arr||!arr.length){m.textContent='Nenhuma letra encontrada no LRCLIB. Tente ajustar o nome ou use Buscar pelo Xbox.';return;}"
"m.textContent='Toque em uma letra para mandar para a TV do Xbox:';"
"arr.slice(0,6).forEach(it=>{const txt=it.syncedLyrics||it.plainLyrics||'';if(!txt)return;"
"const d=document.createElement('div');d.className='item';"
"d.innerHTML='<span>'+(it.syncedLyrics?'♪ ':'TXT ')+(it.artistName||'')+' - '+(it.trackName||'')+'</span><small>'+(it.syncedLyrics?'Sincronizada':'Texto')+'</small>';"
"d.onclick=async()=>{document.getElementById('lyrtxt').value=txt;await sendLyricsToXbox(txt,'LRCLIB');};box.appendChild(d);});}"
"catch(e){m.textContent='Sem acesso ao LRCLIB no celular ('+e.message+'). Tentando busca pelo Xbox...';searchLyricsXbox();}}"
"async function searchLyricsXbox(){const q=document.getElementById('lyrq').value.trim(),m=document.getElementById('lyrmsg');"
"m.textContent='Xbox 360 buscando letra online...';"
"await fetch('/api/lyrics/search?q='+encodeURIComponent(q),{method:'POST'});setTimeout(()=>{loadLyricsInfo();poll();},2200);}"
"function pickLyricsFile(inp){const f=inp.files&&inp.files[0];if(!f)return;const fr=new FileReader();"
"fr.onload=()=>{document.getElementById('lyrtxt').value=String(fr.result||'');saveLyricsText();};fr.readAsText(f,'utf-8');}"
"async function sendLyricsToXbox(txt,src){const m=document.getElementById('lyrmsg');m.textContent='Enviando letra para a TV do Xbox...';"
"const r=await fetch('/api/lyrics/save?save=1&src='+encodeURIComponent(src||'Celular'),{method:'POST',body:txt});"
"const j=await r.json();m.textContent=j.ok?('Letra aplicada na TV! ('+j.count+' linhas'+(j.saved?', salva em /Letras no USB':'')+')'):'Erro ao salvar letra.';poll();}"
"function saveLyricsText(){const t=document.getElementById('lyrtxt').value;if(!t.trim()){document.getElementById('lyrmsg').textContent='Cole ou busque uma letra primeiro.';return;}sendLyricsToXbox(t,'Celular');}"
"poll();"
"</script></body></html>";

// ---------------------------------------------------------------------------
// UPnP / DLNA SCPD XML descriptors
// ---------------------------------------------------------------------------
static const char g_dlna_avt_xml[] =
"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
"<specVersion><major>1</major><minor>0</minor></specVersion>"
"<actionList>"
"<action><name>SetAVTransportURI</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
"<argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>Play</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>Pause</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>Stop</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetTransportInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
"<argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>"
"<argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetPositionInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>"
"<argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
"<argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>"
"<argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>"
"<argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
"<argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>"
"<argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>"
"<argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetMediaInfo</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>"
"<argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>"
"<argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
"<argument><name>CurrentURIMetaData</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
"<argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
"<argument><name>NextURIMetaData</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
"<argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PlaybackStorageMedium</relatedStateVariable></argument>"
"<argument><name>RecordMedium</name><direction>out</direction><relatedStateVariable>RecordStorageMedium</relatedStateVariable></argument>"
"<argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordMediumWriteStatus</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetCurrentTransportActions</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Actions</name><direction>out</direction><relatedStateVariable>CurrentTransportActions</relatedStateVariable></argument>"
"</argumentList></action>"
"</actionList>"
"<serviceStateTable>"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>RecordMediumWriteStatus</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentTransportActions</name><dataType>string</dataType></stateVariable>"
"</serviceStateTable></scpd>";

static const char g_dlna_rc_xml[] =
"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
"<specVersion><major>1</major><minor>0</minor></specVersion>"
"<actionList>"
"<action><name>GetVolume</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>SetVolume</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetMute</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>SetMute</name><argumentList>"
"<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
"<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
"<argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
"</argumentList></action>"
"</actionList>"
"<serviceStateTable>"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>"
"</serviceStateTable></scpd>";

static const char g_dlna_cm_xml[] =
"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
"<specVersion><major>1</major><minor>0</minor></specVersion>"
"<actionList>"
"<action><name>GetProtocolInfo</name><argumentList>"
"<argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>"
"<argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>"
"</argumentList></action>"
"<action><name>GetCurrentConnectionIDs</name><argumentList>"
"<argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>"
"</argumentList></action>"
"</actionList>"
"<serviceStateTable>"
"<stateVariable sendEvents=\"no\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>"
"<stateVariable sendEvents=\"no\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>"
"</serviceStateTable></scpd>";

static const char g_dlna_sink_protocols[] =
	"http-get:*:audio/mpeg:*,"
	"http-get:*:audio/mp3:*,"
	"http-get:*:audio/wav:*,"
	"http-get:*:audio/x-wav:*,"
	"http-get:*:audio/wave:*,"
	"http-get:*:audio/L16;rate=44100;channels=2:*,"
	"http-get:*:audio/L16;rate=48000;channels=2:*,"
	"http-get:*:audio/L16:*,"
	"http-get:*:audio/flac:*,"
	"http-get:*:audio/x-flac:*,"
	"http-get:*:audio/ogg:*,"
	"http-get:*:application/ogg:*";

static void format_dlna_hms(double sec, char *out, size_t cap)
{
	if (sec < 0.0) sec = 0.0;
	unsigned long s = (unsigned long)sec;
	unsigned long h = s / 3600ul;
	unsigned long m = (s % 3600ul) / 60ul;
	unsigned long r = s % 60ul;
	snprintf(out, cap, "%02lu:%02lu:%02lu", h, m, r);
}

// ---------------------------------------------------------------------------
// SSDP Discovery (UDP 239.255.255.250:1900)
// ---------------------------------------------------------------------------
static int open_ssdp_socket(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	int reuse = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
	int bcast = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	sa.sin_port = htons(WCAST_SSDP_PORT);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		// Fallback: unbound UDP socket can still send NOTIFY announces
		close(fd);
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd < 0)
			return -1;
		(void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
	}

	// Join SSDP multicast group 239.255.255.250 (best-effort; some kernels ignore)
#ifdef IP_ADD_MEMBERSHIP
	struct ip_mreq mreq;
	memset(&mreq, 0, sizeof(mreq));
	(void)inet_pton(AF_INET, "239.255.255.250", &mreq.imr_multiaddr);
	mreq.imr_interface.s_addr = htonl(INADDR_ANY);
	(void)setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
#else
	struct {
		in_addr_t imr_multiaddr;
		in_addr_t imr_interface;
	} mreq;
	memset(&mreq, 0, sizeof(mreq));
	(void)inet_pton(AF_INET, "239.255.255.250", &mreq.imr_multiaddr);
	mreq.imr_interface = htonl(INADDR_ANY);
	(void)setsockopt(fd, IPPROTO_IP, 12 /* Winsock IP_ADD_MEMBERSHIP */, &mreq, sizeof(mreq));
#endif

	wcast_set_nonblock(fd);
	return fd;
}

static void ssdp_send_notify(WebCastServer *srv, bool alive)
{
	if (!srv || srv->ssdp_fd < 0)
		return;
	char ip[32], uuid[64];
	uint16_t port = 0;
	pthread_mutex_lock(&srv->lock);
	if (!srv->has_ip || srv->bound_port == 0) {
		pthread_mutex_unlock(&srv->lock);
		return;
	}
	snprintf(ip, sizeof(ip), "%s", srv->ip_str);
	snprintf(uuid, sizeof(uuid), "%s", srv->uuid);
	port = srv->bound_port;
	pthread_mutex_unlock(&srv->lock);

	static const char *const nts[5] = {
		"upnp:rootdevice",
		"urn:schemas-upnp-org:device:MediaRenderer:1",
		"urn:schemas-upnp-org:service:AVTransport:1",
		"urn:schemas-upnp-org:service:RenderingControl:1",
		"urn:schemas-upnp-org:service:ConnectionManager:1",
	};

	struct sockaddr_in mcast;
	memset(&mcast, 0, sizeof(mcast));
	mcast.sin_family = AF_INET;
	(void)inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);
	mcast.sin_port = htons(WCAST_SSDP_PORT);

	for (int i = 0; i < 5; i++) {
		char pkt[512];
		int n = snprintf(pkt, sizeof(pkt),
			"NOTIFY * HTTP/1.1\r\n"
			"HOST: 239.255.255.250:1900\r\n"
				"CACHE-CONTROL: max-age=1800\r\n"
					"LOCATION: http://%s:%u/dlna/device.xml\r\n"
							"NT: %s\r\n"
							"NTS: %s\r\n"
							"SERVER: Xbox360/17559 UPnP/1.0 Celestrino360/1.6.6\r\n"
							"USN: uuid:%s::%s\r\n\r\n",
				ip, (unsigned)port, nts[i],
			alive ? "ssdp:alive" : "ssdp:byebye",
			uuid, nts[i]);
		if (n > 0)
			(void)sendto(srv->ssdp_fd, pkt, (size_t)n, 0, (struct sockaddr *)&mcast, sizeof(mcast));
	}
}

static void ssdp_handle_incoming(WebCastServer *srv)
{
	char buf[1024];
	struct sockaddr_in peer;
	socklen_t plen = sizeof(peer);
	ssize_t n = recvfrom(srv->ssdp_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&peer, &plen);
	if (n <= 0)
		return;
	buf[n] = '\0';
	if (strncmp(buf, "M-SEARCH", 8) != 0)
		return;

	// Check if ST matches our MediaRenderer
	bool match_all = (strstr(buf, "ssdp:all") != NULL);
	bool match_root = (strstr(buf, "upnp:rootdevice") != NULL);
	bool match_mr = (strstr(buf, "MediaRenderer") != NULL);
	bool match_avt = (strstr(buf, "AVTransport") != NULL);
	bool match_rc = (strstr(buf, "RenderingControl") != NULL);
	bool match_cm = (strstr(buf, "ConnectionManager") != NULL);
	if (!match_all && !match_root && !match_mr && !match_avt && !match_rc && !match_cm)
		return;

	char ip[32], uuid[64];
	uint16_t port = 0;
	pthread_mutex_lock(&srv->lock);
	if (!srv->has_ip || srv->bound_port == 0) {
		pthread_mutex_unlock(&srv->lock);
		return;
	}
	snprintf(ip, sizeof(ip), "%s", srv->ip_str);
	snprintf(uuid, sizeof(uuid), "%s", srv->uuid);
	port = srv->bound_port;
	pthread_mutex_unlock(&srv->lock);

	const char *reply_sts[4];
	int rc = 0;
	if (match_all || match_mr) reply_sts[rc++] = "urn:schemas-upnp-org:device:MediaRenderer:1";
	if (match_all || match_root) reply_sts[rc++] = "upnp:rootdevice";
	if (match_all || match_avt) reply_sts[rc++] = "urn:schemas-upnp-org:service:AVTransport:1";
	if (match_all || match_rc) reply_sts[rc++] = "urn:schemas-upnp-org:service:RenderingControl:1";
	if (rc == 0) reply_sts[rc++] = "urn:schemas-upnp-org:device:MediaRenderer:1";

	for (int i = 0; i < rc; i++) {
		char resp[512];
		int rn = snprintf(resp, sizeof(resp),
			"HTTP/1.1 200 OK\r\n"
			"CACHE-CONTROL: max-age=1800\r\n"
				"EXT:\r\n"
							"LOCATION: http://%s:%u/dlna/device.xml\r\n"
							"SERVER: Xbox360/17559 UPnP/1.0 Celestrino360/1.6.6\r\n"
							"ST: %s\r\n"
				"USN: uuid:%s::%s\r\n\r\n",
			ip, (unsigned)port, reply_sts[i], uuid, reply_sts[i]);
		if (rn > 0)
			(void)sendto(srv->ssdp_fd, resp, (size_t)rn, 0, (struct sockaddr *)&peer, plen);
	}
}

// ---------------------------------------------------------------------------
// HTTP Request reader & API / DLNA handlers
// ---------------------------------------------------------------------------
typedef struct {
	int fd;
	char method[16];
	char path[256];
	char query[512];
	char soap_action[160];
	bool is_websocket;
	char ws_key[64];
	size_t content_length;
	bool expect_100;
	uint8_t prebuf[4096];
	size_t pre_pos;
	size_t pre_len;
	size_t body_read;
} HttpReq;

static ssize_t req_read_body(HttpReq *req, void *dst, size_t want)
{
	if (req->content_length > 0 && req->body_read >= req->content_length)
		return 0;
	size_t rem = (req->content_length > 0) ? (req->content_length - req->body_read) : want;
	if (want > rem) want = rem;
	uint8_t *out = (uint8_t *)dst;
	size_t got = 0;

	if (req->pre_pos < req->pre_len) {
		size_t av = req->pre_len - req->pre_pos;
		size_t tk = av < want ? av : want;
		memcpy(out, req->prebuf + req->pre_pos, tk);
		req->pre_pos += tk;
		req->body_read += tk;
		got += tk;
	}
	int idle_ms = 0;
	while (got < want) {
		struct pollfd pfd = { .fd = req->fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, 100);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (pr == 0) {
			idle_ms += 100;
			if (idle_ms > 8000) break;
			continue;
		}
		ssize_t r = recv(req->fd, out + got, want - got, 0);
		if (r <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
				continue;
			break;
		}
		got += (size_t)r;
		req->body_read += (size_t)r;
		idle_ms = 0;
	}
	return (ssize_t)got;
}

static bool req_read_headers(int fd, HttpReq *req)
{
	memset(req, 0, sizeof(*req));
	req->fd = fd;

	char buf[4096];
	size_t len = 0;
	char *hend = NULL;
	int idle_ms = 0;

	while (len + 1 < sizeof(buf)) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, 100);
		if (pr < 0) {
			if (errno == EINTR) continue;
			return false;
		}
		if (pr == 0) {
			idle_ms += 100;
			if (idle_ms > 3000) return false;
			continue;
		}
		ssize_t r = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);
		if (r <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
				continue;
			return false;
		}
		len += (size_t)r;
		buf[len] = '\0';
		hend = strstr(buf, "\r\n\r\n");
		if (hend)
			break;
		idle_ms = 0;
	}
	if (!hend)
		return false;

	// Request line: METHOD TARGET HTTP/1.x
	char *eol = strstr(buf, "\r\n");
	if (!eol)
		return false;
	*eol = '\0';

	char target[768] = { 0 };
	if (sscanf(buf, "%15s %767s", req->method, target) != 2)
		return false;

	char *q = strchr(target, '?');
	if (q) {
		*q = '\0';
		snprintf(req->query, sizeof(req->query), "%s", q + 1);
	}
	snprintf(req->path, sizeof(req->path), "%s", target);

	char *line = eol + 2;
	while (line && line < hend) {
		char *next = strstr(line, "\r\n");
		if (!next || next > hend)
			break;
		*next = '\0';
		if (strncasecmp(line, "Content-Length:", 15) == 0) {
			const char *v = line + 15;
			while (*v == ' ' || *v == '\t') v++;
			req->content_length = (size_t)strtoull(v, NULL, 10);
		} else if (strncasecmp(line, "SOAPACTION:", 11) == 0) {
			const char *v = line + 11;
			while (*v == ' ' || *v == '\t' || *v == '"') v++;
			snprintf(req->soap_action, sizeof(req->soap_action), "%s", v);
			size_t sl = strlen(req->soap_action);
			while (sl > 0 && (req->soap_action[sl - 1] == '"' || req->soap_action[sl - 1] == ' '))
				req->soap_action[--sl] = '\0';
		} else if (strncasecmp(line, "Expect:", 7) == 0) {
			if (str_contains_ci(line + 7, "100-continue"))
				req->expect_100 = true;
		} else if (strncasecmp(line, "Upgrade:", 8) == 0) {
			if (str_contains_ci(line + 8, "websocket"))
				req->is_websocket = true;
		} else if (strncasecmp(line, "Sec-WebSocket-Key:", 18) == 0) {
			const char *v = line + 18;
			while (*v == ' ' || *v == '\t') v++;
			snprintf(req->ws_key, sizeof(req->ws_key), "%s", v);
			size_t kl = strlen(req->ws_key);
			while (kl > 0 && (req->ws_key[kl - 1] == ' ' || req->ws_key[kl - 1] == '\t'))
				req->ws_key[--kl] = '\0';
		}
		line = next + 2;
	}

	size_t body_off = (size_t)((hend + 4) - buf);
	size_t extra = len - body_off;
	if (extra > sizeof(req->prebuf))
		extra = sizeof(req->prebuf);
	if (extra > 0) {
		memcpy(req->prebuf, hend + 4, extra);
		req->pre_len = extra;
		req->pre_pos = 0;
	}

	if (req->expect_100) {
		static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
		(void)send_all(fd, cont, sizeof(cont) - 1);
	}
	return true;
}

static void handle_api_status(WebCastServer *srv, int fd)
{
	AudioSnapshot as;
	audio_engine_get_snapshot(srv->audio, &as);

	char title_j[META_TEXT_MAX * 2];
	char artist_j[META_TEXT_MAX * 2];
	char album_j[META_TEXT_MAX * 2];
	char src_j[64];
	json_escape(as.title, title_j, sizeof(title_j));
	json_escape(as.artist, artist_j, sizeof(artist_j));
	json_escape(as.album, album_j, sizeof(album_j));
	json_escape(as.source_label[0] ? as.source_label : "PRONTO", src_j, sizeof(src_j));

	const char *st = "stopped";
	if (as.state == AUDIO_STATE_PLAYING) st = "playing";
	else if (as.state == AUDIO_STATE_PAUSED) st = "paused";
	else if (as.state == AUDIO_STATE_LOADING) st = "loading";

	char drv_json[256];
	size_t dp = 0;
	drv_json[dp++] = '[';
	bool shuf = false, dlna = false;
	int rep = 0, lay = 0, ui_lang = 0, ui_heat = 0, ui_heat_lvl = 0;
	pthread_mutex_lock(&srv->lock);
	shuf = srv->ui_shuffle;
	rep = srv->ui_repeat;
	lay = srv->ui_layout;
	ui_lang = srv->ui_lang;
	ui_heat = srv->ui_heat_sec;
	ui_heat_lvl = srv->ui_heat_level;
	dlna = srv->ssdp_ok;
	for (int i = 0; i < srv->drive_count; i++) {
		char lj[48];
		json_escape(srv->drives[i].label, lj, sizeof(lj));
		int n = snprintf(drv_json + dp, sizeof(drv_json) - dp, "%s\"%s\"", i > 0 ? "," : "", lj);
		if (n > 0 && dp + (size_t)n + 2 < sizeof(drv_json))
			dp += (size_t)n;
	}
	pthread_mutex_unlock(&srv->lock);
	drv_json[dp++] = ']';
	drv_json[dp] = '\0';

	int lyr_st = 0, lyr_cnt = 0;
		bool lyr_sync = false;
		char lyr_src_j[64] = "";
		if (srv->lyrics) {
			LyricsSnapshot ls;
			lyrics_get_snapshot(srv->lyrics, &ls);
			lyr_st = ls.fetching ? 1 : (ls.loaded ? 2 : 0);
			lyr_cnt = ls.line_count;
			lyr_sync = ls.synced;
			json_escape(ls.source, lyr_src_j, sizeof(lyr_src_j));
		}

	char out[2048];
	char mch[512];
	snprintf(mch, sizeof(mch), "[{\"on\":%s,\"lvl\":%d,\"vol\":%d,\"pk\":%u},{\"on\":%s,\"lvl\":%d,\"vol\":%d,\"pk\":%u},{\"on\":%s,\"lvl\":%d,\"vol\":%d,\"pk\":%u},{\"on\":%s,\"lvl\":%d,\"vol\":%d,\"pk\":%u}]", as.mic_chan_active[0] ? "true" : "false", (int)(as.mic_chan_level[0] * 100.0f + 0.5f), (int)(as.mic_chan_vol[0] * 100.0f + 0.5f), (unsigned)as.mic_chan_pkts[0], as.mic_chan_active[1] ? "true" : "false", (int)(as.mic_chan_level[1] * 100.0f + 0.5f), (int)(as.mic_chan_vol[1] * 100.0f + 0.5f), (unsigned)as.mic_chan_pkts[1], as.mic_chan_active[2] ? "true" : "false", (int)(as.mic_chan_level[2] * 100.0f + 0.5f), (int)(as.mic_chan_vol[2] * 100.0f + 0.5f), (unsigned)as.mic_chan_pkts[2], as.mic_chan_active[3] ? "true" : "false", (int)(as.mic_chan_level[3] * 100.0f + 0.5f), (int)(as.mic_chan_vol[3] * 100.0f + 0.5f), (unsigned)as.mic_chan_pkts[3]);
	snprintf(out, sizeof(out),
		"{\"state\":\"%s\",\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\","
		"\"source\":\"%s\",\"fmt\":\"%s\",\"live\":%s,\"has_art\":%s,"
		"\"meta_gen\":%u,\"fin_seq\":%u,\"pos\":%.1f,\"dur\":%.1f,"
		"\"vol\":%d,\"eq\":%d,\"shuffle\":%s,\"repeat\":%d,\"layout\":%d,"
		"\"dlna\":%s,\"drives\":%s,"
		"\"karaoke\":%s,\"mic_on\":%s,\"mic_lvl\":%d,\"kmusic\":%d,\"kmic\":%d,"
		"\"mic_pkts\":%u,\"ws_on\":%s,\"ws_pkts\":%u,"
		"\"vcut\":%d,\"echo\":%d,\"kacc\":%s,\"kduck\":%s,\"kduck_depth\":%d,\"ksens\":%d,\"kduck_gain\":%d,"
		"\"kshift\":%d,\"mch\":%s,"
		"\"lyr_st\":%d,\"lyr_cnt\":%d,\"lyr_sync\":%s,\"lyr_src\":\"%s\",\"lang\":%d,\"heat\":%d,\"heat_lvl\":%d}",
		st, title_j, artist_j, album_j, src_j,
		browser_format_label(as.format),
		as.is_live_stream ? "true" : "false",
		as.has_art ? "true" : "false",
		(unsigned)as.meta_generation,
		(unsigned)as.track_finished_seq,
		as.position_sec, as.duration_sec,
		(int)(as.volume * 100.0f + 0.5f),
		as.eq_preset,
		shuf ? "true" : "false",
		rep, lay,
		dlna ? "true" : "false",
		drv_json,
		as.karaoke_enabled ? "true" : "false",
		as.mic_active ? "true" : "false",
		(int)(as.mic_level * 100.0f + 0.5f),
		(int)(as.karaoke_music_vol * 100.0f + 0.5f),
		(int)(as.karaoke_mic_vol * 100.0f + 0.5f),
		(unsigned)as.mic_rx_pkts,
		__atomic_load_n(&srv->ws_mic_running, __ATOMIC_ACQUIRE) ? "true" : "false",
		(unsigned)__atomic_load_n(&srv->ws_mic_rx_pkts, __ATOMIC_ACQUIRE),
		as.karaoke_vocal_cut,
		as.karaoke_echo_level,
		as.karaoke_accomp ? "true" : "false",
		as.karaoke_duck ? "true" : "false",
		as.karaoke_duck_depth,
		as.karaoke_sensitivity,
		(int)(as.karaoke_duck_gain * 100.0f + 0.5f),
		as.karaoke_music_shift_ms, mch,
		lyr_st, lyr_cnt,
		lyr_sync ? "true" : "false",
		lyr_src_j, ui_lang, ui_heat, ui_heat_lvl);
	send_json(fd, 200, out);
}

static void handle_api_art_bmp(WebCastServer *srv, int fd)
{
	uint32_t *argb = (uint32_t *)malloc((size_t)META_ART_SIZE * META_ART_SIZE * sizeof(uint32_t));
	if (!argb) {
		send_http_response(fd, 500, "Error", "text/plain", "oom", 3);
		return;
	}
	uint32_t gen = 0;
	bool ok = audio_engine_copy_art(srv->audio, argb, &gen);
	if (!ok) {
		free(argb);
		send_http_response(fd, 404, "Not Found", "text/plain", "no art", 6);
		return;
	}

	const uint32_t w = META_ART_SIZE;
	const uint32_t h = META_ART_SIZE;
	const uint32_t img_sz = w * h * 3u;
	const uint32_t file_sz = 54u + img_sz;

	uint8_t bmp[54];
	memset(bmp, 0, sizeof(bmp));
	bmp[0] = 'B'; bmp[1] = 'M';
	bmp[2] = (uint8_t)(file_sz & 0xFFu);
	bmp[3] = (uint8_t)((file_sz >> 8) & 0xFFu);
	bmp[4] = (uint8_t)((file_sz >> 16) & 0xFFu);
	bmp[5] = (uint8_t)((file_sz >> 24) & 0xFFu);
	bmp[10] = 54;
	bmp[14] = 40;
	bmp[18] = (uint8_t)(w & 0xFFu); bmp[19] = (uint8_t)((w >> 8) & 0xFFu);
	bmp[22] = (uint8_t)(h & 0xFFu); bmp[23] = (uint8_t)((h >> 8) & 0xFFu);
	bmp[26] = 1;
	bmp[28] = 24;
	bmp[34] = (uint8_t)(img_sz & 0xFFu);
	bmp[35] = (uint8_t)((img_sz >> 8) & 0xFFu);
	bmp[36] = (uint8_t)((img_sz >> 16) & 0xFFu);
	bmp[37] = (uint8_t)((img_sz >> 24) & 0xFFu);

	char hdr[256];
	int hlen = snprintf(hdr, sizeof(hdr),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: image/bmp\r\n"
		"Content-Length: %u\r\n"
		"Cache-Control: max-age=3600\r\n"
		"Connection: close\r\n\r\n",
		(unsigned)file_sz);

	if (send_all(fd, hdr, (size_t)hlen) && send_all(fd, bmp, sizeof(bmp))) {
		// BMP rows are bottom-to-top, 24-bit BGR (row stride = 256*3 = 768, already 4-byte aligned!)
		uint8_t row[META_ART_SIZE * 3];
		for (int y = (int)h - 1; y >= 0; y--) {
			const uint32_t *src = argb + (size_t)y * w;
			for (uint32_t x = 0; x < w; x++) {
				uint32_t px = src[x];
				row[x * 3 + 0] = (uint8_t)(px & 0xFFu);         // B
				row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFFu);  // G
				row[x * 3 + 2] = (uint8_t)((px >> 16) & 0xFFu); // R
			}
			if (!send_all(fd, row, sizeof(row)))
				break;
		}
	}
	free(argb);
}

static void handle_api_cmd(WebCastServer *srv, HttpReq *req)
{
	char act[32], v1[BROWSER_MAX_PATH], v2[64];
	query_param(req->query, "a", act, sizeof(act));
	query_param(req->query, "v", v1, sizeof(v1));
	query_param(req->query, "v2", v2, sizeof(v2));

	WebCastCommand c;
	memset(&c, 0, sizeof(c));

	if (strcmp(act, "play_pause") == 0) {
		audio_engine_toggle_pause(srv->audio);
		c.type = WCAST_CMD_PLAY_PAUSE;
	} else if (strcmp(act, "stop") == 0) {
		audio_engine_stop(srv->audio);
		c.type = WCAST_CMD_STOP;
	} else if (strcmp(act, "next") == 0) {
		c.type = WCAST_CMD_NEXT;
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "prev") == 0) {
		c.type = WCAST_CMD_PREV;
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "seek_rel") == 0) {
		audio_engine_seek_relative(srv->audio, strtod(v1, NULL));
	} else if (strcmp(act, "set_vol") == 0) {
		float vf = (float)atoi(v1) / 100.0f;
		audio_engine_set_volume(srv->audio, vf);
	} else if (strcmp(act, "set_eq") == 0) {
		audio_engine_set_eq_preset(srv->audio, atoi(v1));
	} else if (strcmp(act, "toggle_shuffle") == 0) {
		c.type = WCAST_CMD_TOGGLE_SHUFFLE;
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "cycle_repeat") == 0) {
		c.type = WCAST_CMD_CYCLE_REPEAT;
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "cycle_layout") == 0) {
		c.type = WCAST_CMD_CYCLE_LAYOUT;
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "play_pl") == 0) {
		c.type = WCAST_CMD_PLAY_PLAYLIST;
		c.ival = atoi(v1);
		c.ival2 = atoi(v2);
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "set_lang") == 0) {
		c.type = WCAST_CMD_SET_LANGUAGE;
		c.ival = atoi(v1);
		wcast_push_cmd(srv, &c);
	} else if (strcmp(act, "play_path") == 0 && v1[0]) {
		c.type = WCAST_CMD_PLAY_PATH;
		snprintf(c.path, sizeof(c.path), "%s", v1);
		wcast_push_cmd(srv, &c);
	}

	send_json(req->fd, 200, "{\"ok\":true}");
}

static void ensure_dir_path(const char *native_root, const char *rel_dir, char *out_dir, size_t cap)
{
	snprintf(out_dir, cap, "%s", native_root);
	size_t n = strlen(out_dir);
	while (n > 0 && (out_dir[n - 1] == '/' || out_dir[n - 1] == '\\'))
		out_dir[--n] = '\0';

	if (!rel_dir || !rel_dir[0])
		return;

	char clean[128];
	sanitize_fatx_filename(rel_dir, clean, sizeof(clean));
	if (clean[0] && strcmp(clean, ".") != 0 && strcmp(clean, "..") != 0) {
		size_t cur = strlen(out_dir);
		snprintf(out_dir + cur, cap - cur, "/%s", clean);
		(void)mkdir(out_dir, 0777);
	}
}

static void handle_api_cast(WebCastServer *srv, HttpReq *req)
{
	char name[160], save_str[8];
	query_param(req->query, "name", name, sizeof(name));
	query_param(req->query, "save", save_str, sizeof(save_str));
	if (!name[0])
		snprintf(name, sizeof(name), "musica_celular.mp3");

	if (req->content_length == 0 || req->content_length > WCAST_MAX_CAST_BYTES) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Tamanho inválido (máx 24 MB)\"}");
		return;
	}

	uint8_t *buf = (uint8_t *)malloc(req->content_length);
	if (!buf) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Sem memória disponível no Xbox\"}");
		return;
	}
	ssize_t got = req_read_body(req, buf, req->content_length);
	if (got <= 16) {
		free(buf);
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Transferência interrompida\"}");
		return;
	}

	// Optional: also save copy to USB0/Celestrino_Cast/
	if (save_str[0] == '1') {
		char root[32] = { 0 };
		pthread_mutex_lock(&srv->lock);
		if (srv->drive_count > 0)
			snprintf(root, sizeof(root), "%s", srv->drives[0].native);
		pthread_mutex_unlock(&srv->lock);
		if (root[0]) {
			char dir[256], safe[64], full[BROWSER_MAX_PATH];
			ensure_dir_path(root, "Celestrino_Cast", dir, sizeof(dir));
			sanitize_fatx_filename(name, safe, sizeof(safe));
			snprintf(full, sizeof(full), "%s/%s", dir, safe);
			int f = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (f >= 0) {
				size_t off = 0;
				while (off < (size_t)got) {
					size_t ch = ((size_t)got - off > 65536) ? 65536 : ((size_t)got - off);
					ssize_t w = write(f, buf + off, ch);
					if (w <= 0) break;
					off += (size_t)w;
				}
				close(f);
				WebCastCommand rc = { .type = WCAST_CMD_RESCAN };
				wcast_push_cmd(srv, &rc);
			}
		}
	}

	AudioFormat fmt = browser_detect_format(name);
	audio_engine_play_memory(srv->audio, buf, (size_t)got, fmt, name, NULL);

	pthread_mutex_lock(&srv->lock);
	srv->cast_count++;
	pthread_mutex_unlock(&srv->lock);
	wcast_set_event(srv, "Cast Wi-Fi: %s", name);
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_live_start(WebCastServer *srv, HttpReq *req)
{
	char name[160], rate_s[16];
	query_param(req->query, "name", name, sizeof(name));
	query_param(req->query, "rate", rate_s, sizeof(rate_s));
	uint32_t rate = (uint32_t)atoi(rate_s);
	if (rate < 8000 || rate > 192000)
		rate = AUDIO_OUT_RATE;

	bool ok = audio_engine_live_start(srv->audio, name[0] ? name : "Áudio ao Vivo do Celular",
		"Celular (Stream Ao Vivo)", rate);
	if (ok) {
		pthread_mutex_lock(&srv->lock);
		srv->cast_count++;
		pthread_mutex_unlock(&srv->lock);
		wcast_set_event(srv, "Ao vivo: %s", name[0] ? name : "Celular");
		send_json(req->fd, 200, "{\"ok\":true}");
	} else {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Falha ao iniciar modo ao vivo\"}");
	}
}

static void handle_api_live_chunk(WebCastServer *srv, HttpReq *req)
{
	if (req->content_length == 0 || req->content_length > WCAST_MAX_LIVE_CHUNK) {
		send_json(req->fd, 400, "{\"ok\":false}");
		return;
	}
	uint8_t chunk[32768];
	size_t rem = req->content_length;
	size_t carry = 0;
	uint8_t carry_b[4];
	while (rem > 0) {
		size_t want = rem > sizeof(chunk) - carry ? sizeof(chunk) - carry : rem;
		if (carry > 0)
			memcpy(chunk, carry_b, carry);
		ssize_t r = req_read_body(req, chunk + carry, want);
		if (r <= 0)
			break;
		size_t total = carry + (size_t)r;
		size_t frames = total / 4;
		if (frames > 0)
			audio_engine_live_push_s16le(srv->audio, chunk, frames);
		carry = total - frames * 4;
		if (carry > 0)
			memcpy(carry_b, chunk + frames * 4, carry);
		rem -= (size_t)r;
	}
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_stream_url(WebCastServer *srv, HttpReq *req)
{
	char url[BROWSER_MAX_PATH], title[META_TEXT_MAX];
	query_param(req->query, "url", url, sizeof(url));
	query_param(req->query, "title", title, sizeof(title));
	if (strncasecmp(url, "http://", 7) != 0) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Somente links http:// são suportados\"}");
		return;
	}
	audio_engine_play_url(srv->audio, url, title[0] ? title : "Rádio / Stream HTTP",
		"Stream Wi-Fi", "Celestrino Cast");
	pthread_mutex_lock(&srv->lock);
	srv->cast_count++;
	pthread_mutex_unlock(&srv->lock);
	wcast_set_event(srv, "Stream HTTP: %s", title[0] ? title : url);
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_upload(WebCastServer *srv, HttpReq *req)
{
	char drv_s[16], dir_s[128], name_s[160];
	query_param(req->query, "drive", drv_s, sizeof(drv_s));
	query_param(req->query, "dir", dir_s, sizeof(dir_s));
	query_param(req->query, "name", name_s, sizeof(name_s));

	if (req->content_length == 0 || req->content_length > WCAST_MAX_UPLOAD_BYTES) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Arquivo muito grande ou vazio\"}");
		return;
	}

	int drv_idx = atoi(drv_s);
	char root[32] = { 0 };
	pthread_mutex_lock(&srv->lock);
	if (drv_idx < 0 || drv_idx >= srv->drive_count)
		drv_idx = 0;
	if (srv->drive_count > 0)
		snprintf(root, sizeof(root), "%s", srv->drives[drv_idx].native);
	pthread_mutex_unlock(&srv->lock);

	if (!root[0]) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Nenhum pendrive/HD montado\"}");
		return;
	}

	char dst_dir[256], safe[64], full[BROWSER_MAX_PATH];
	ensure_dir_path(root, dir_s[0] ? dir_s : "Musicas_Celular", dst_dir, sizeof(dst_dir));
	sanitize_fatx_filename(name_s[0] ? name_s : "musica.mp3", safe, sizeof(safe));
	snprintf(full, sizeof(full), "%s/%s", dst_dir, safe);

	int f = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (f < 0) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Erro ao criar arquivo no USB\"}");
		return;
	}

	uint8_t *io = (uint8_t *)malloc(65536);
	if (!io) {
		close(f);
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Sem memória\"}");
		return;
	}

	size_t rem = req->content_length;
	bool ok = true;
	while (rem > 0) {
		size_t want = rem > 65536 ? 65536 : rem;
		ssize_t r = req_read_body(req, io, want);
		if (r <= 0) {
			ok = false;
			break;
		}
		size_t off = 0;
		while (off < (size_t)r) {
			ssize_t w = write(f, io + off, (size_t)r - off);
			if (w <= 0) {
				ok = false;
				break;
			}
			off += (size_t)w;
		}
		if (!ok) break;
		rem -= (size_t)r;
	}
	free(io);
	close(f);

	if (!ok) {
		(void)unlink(full);
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Falha durante gravação\"}");
		return;
	}

	pthread_mutex_lock(&srv->lock);
	srv->upload_count++;
	pthread_mutex_unlock(&srv->lock);
	wcast_set_event(srv, "Enviado: %s", safe);

	WebCastCommand rc = { .type = WCAST_CMD_RESCAN };
	wcast_push_cmd(srv, &rc);
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_upload_cover(WebCastServer *srv, HttpReq *req)
{
	char folder_s[8], name_s[128];
	query_param(req->query, "folder", folder_s, sizeof(folder_s));
	query_param(req->query, "name", name_s, sizeof(name_s));
	bool whole_folder = (folder_s[0] == '1');

	if (req->content_length < 16 || req->content_length > WCAST_MAX_COVER_BYTES) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Imagem inválida (máx 8 MB)\"}");
		return;
	}

	AudioSnapshot as;
	audio_engine_get_snapshot(srv->audio, &as);
	if (!as.current_path[0] || strncmp(as.current_path, "http://", 7) == 0 ||
	    strncmp(as.current_path, "wifi", 4) == 0) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Toque primeiro uma música do USB/HDD para salvar a capa\"}");
		return;
	}

	uint8_t *buf = (uint8_t *)malloc(req->content_length);
	if (!buf) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"Sem memória\"}");
		return;
	}
	ssize_t got = req_read_body(req, buf, req->content_length);
	if (got < 16) {
		free(buf);
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Envio incompleto\"}");
		return;
	}

	const char *ext = "jpg";
	if (got >= 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G')
		ext = "png";

	char saved[BROWSER_MAX_PATH];
	bool ok = metadata_save_cover_bytes(buf, (size_t)got, ext, as.current_path, whole_folder, saved, sizeof(saved));
	free(buf);

	if (!ok) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"Imagem não reconhecida (use JPG ou PNG)\"}");
		return;
	}

	audio_engine_reload_art(srv->audio);
	WebCastCommand rc = { .type = WCAST_CMD_RELOAD_COVER };
	wcast_push_cmd(srv, &rc);
	wcast_set_event(srv, "Capa aplicada via Wi-Fi!");
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_playlists(WebCastServer *srv, int fd)
{
	char *out = (char *)malloc(8192);
	if (!out) {
		send_json(fd, 500, "{\"items\":[]}");
		return;
	}
	size_t p = 0;
	p += (size_t)snprintf(out + p, 8192 - p, "{\"items\":[");
	pthread_mutex_lock(&srv->lock);
	for (int i = 0; i < srv->pl_snap_count; i++) {
		char nj[PLAYLIST_MAX_NAME * 2];
		json_escape(srv->pl_snap[i].name, nj, sizeof(nj));
		int n = snprintf(out + p, 8192 - p, "%s{\"idx\":%d,\"name\":\"%s\",\"count\":%d}",
			i > 0 ? "," : "", i, nj, srv->pl_snap[i].track_count);
		if (n > 0 && p + (size_t)n + 16 < 8192)
			p += (size_t)n;
	}
	pthread_mutex_unlock(&srv->lock);
	snprintf(out + p, 8192 - p, "]}");
	send_json(fd, 200, out);
	free(out);
}

static void handle_api_playlist_tracks(WebCastServer *srv, HttpReq *req)
{
	char idx_s[16];
	query_param(req->query, "idx", idx_s, sizeof(idx_s));
	int idx = atoi(idx_s);

	size_t cap = 65536;
	char *out = (char *)malloc(cap);
	if (!out) {
		send_json(req->fd, 500, "{\"tracks\":[]}");
		return;
	}
	size_t p = 0;
	p += (size_t)snprintf(out + p, cap - p, "{\"tracks\":[");
	pthread_mutex_lock(&srv->lock);
	if (idx >= 0 && idx < srv->pl_snap_count) {
		const PlSnapItem *pl = &srv->pl_snap[idx];
		for (int i = 0; i < pl->track_count && i < 300; i++) {
			const char *full = pl->tracks[i];
			const char *base = strrchr(full, '/');
			base = base ? (base + 1) : full;
			char nj[256];
			json_escape(base, nj, sizeof(nj));
			int n = snprintf(out + p, cap - p, "%s{\"name\":\"%s\"}", i > 0 ? "," : "", nj);
			if (n > 0 && p + (size_t)n + 16 < cap)
				p += (size_t)n;
			else
				break;
		}
	}
	pthread_mutex_unlock(&srv->lock);
	snprintf(out + p, cap - p, "]}");
	send_json(req->fd, 200, out);
	free(out);
}

static void handle_api_files(WebCastServer *srv, HttpReq *req)
{
	char dir[BROWSER_MAX_PATH];
	query_param(req->query, "dir", dir, sizeof(dir));

	size_t cap = 65536;
	char *out = (char *)malloc(cap);
	if (!out) {
		send_json(req->fd, 500, "{\"items\":[]}");
		return;
	}
	size_t p = 0;

	if (!dir[0]) {
		// List mounted drives
		p += (size_t)snprintf(out + p, cap - p, "{\"dir\":\"\",\"items\":[");
		pthread_mutex_lock(&srv->lock);
		for (int i = 0; i < srv->drive_count; i++) {
			char lj[64], pj[96];
			json_escape(srv->drives[i].label, lj, sizeof(lj));
			json_escape(srv->drives[i].native, pj, sizeof(pj));
			int n = snprintf(out + p, cap - p, "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":true}",
				i > 0 ? "," : "", lj, pj);
			if (n > 0 && p + (size_t)n + 16 < cap) p += (size_t)n;
		}
		pthread_mutex_unlock(&srv->lock);
		snprintf(out + p, cap - p, "]}");
		send_json(req->fd, 200, out);
		free(out);
		return;
	}

	// Compute parent path
	char parent[BROWSER_MAX_PATH] = { 0 };
	size_t dl = strlen(dir);
	while (dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\'))
		dl--;
	const char *last_slash = NULL;
	for (size_t i = 0; i < dl; i++) {
		if (dir[i] == '/' || dir[i] == '\\')
			last_slash = dir + i;
	}
	if (last_slash && last_slash > dir) {
		size_t pl = (size_t)(last_slash - dir) + 1;
		if (pl < sizeof(parent)) {
			memcpy(parent, dir, pl);
			parent[pl] = '\0';
		}
	}

	char dj[BROWSER_MAX_PATH * 2], pj[BROWSER_MAX_PATH * 2];
	json_escape(dir, dj, sizeof(dj));
	json_escape(parent, pj, sizeof(pj));
	p += (size_t)snprintf(out + p, cap - p, "{\"dir\":\"%s\",\"parent\":\"%s\",\"items\":[", dj, pj);

	DIR *dp = opendir(dir);
	if (dp) {
		struct dirent *de;
		int count = 0;
		while ((de = readdir(dp)) != NULL && count < 200) {
			if (de->d_name[0] == '.') continue;
			char full[BROWSER_MAX_PATH];
			size_t l = strlen(dir);
			if (l > 0 && (dir[l - 1] == '/' || dir[l - 1] == '\\'))
				snprintf(full, sizeof(full), "%s%s", dir, de->d_name);
			else
				snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);

			bool is_dir = (de->d_type == DT_DIR);
			if (de->d_type == DT_UNKNOWN) {
				struct stat st;
				if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
					is_dir = true;
			}
			if (!is_dir && browser_detect_format(de->d_name) == AUDIO_FMT_NONE)
				continue;

			char nj[256], fj[BROWSER_MAX_PATH * 2];
			json_escape(de->d_name, nj, sizeof(nj));
			json_escape(full, fj, sizeof(fj));
			int n = snprintf(out + p, cap - p, "%s{\"name\":\"%s\",\"path\":\"%s\",\"dir\":%s}",
				count > 0 ? "," : "", nj, fj, is_dir ? "true" : "false");
			if (n > 0 && p + (size_t)n + 16 < cap) {
				p += (size_t)n;
				count++;
			} else {
				break;
			}
		}
		closedir(dp);
	}
	snprintf(out + p, cap - p, "]}");
	send_json(req->fd, 200, out);
	free(out);
}

// ---------------------------------------------------------------------------
// Karaoke live microphone, mixer config & lyrics HTTP API
// ---------------------------------------------------------------------------
static void handle_api_karaoke_mic(WebCastServer *srv, HttpReq *req)
{
	char sr_s[16];
	uint32_t sr = 24000;
	if (query_param(req->query, "sr", sr_s, sizeof(sr_s))) {
		uint32_t v = (uint32_t)atoi(sr_s);
		if (v >= 8000 && v <= 96000) sr = v;
	}
	// Multi-mic fallback (v1.6.4): the phone tells us its channel (?chan=N)
	// so HTTP fallback chunks land on the same slot as its WebSocket did.
	int chan = 0;
	char ch_s[8];
	if (query_param(req->query, "chan", ch_s, sizeof(ch_s))) {
		int v = atoi(ch_s);
		if (v >= 0 && v <= 3) chan = v;
	}

	size_t len = req->content_length;
	if (len == 0 || len > 65536) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"tamanho invalido\"}");
		return;
	}

	uint8_t sbuf[8192];
	uint8_t *buf = (len <= sizeof(sbuf)) ? sbuf : (uint8_t *)malloc(len);
	if (!buf) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"oom\"}");
		return;
	}
	ssize_t got = req_read_body(req, buf, len);
	if (got >= 2) {
		audio_engine_karaoke_push_mic_s16le_chan(srv->audio, chan, buf, (size_t)got / 2, sr);
	}
	if (buf != sbuf)
		free(buf);
	send_json(req->fd, 200, "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// Minimal RFC 6455 WebSocket SHA-1 + Base64 + dedicated low-latency mic thread
// ---------------------------------------------------------------------------
static inline uint32_t sha1_rol(uint32_t v, unsigned bits)
{
	return (v << bits) | (v >> (32u - bits));
}

static void sha1_compute(const uint8_t *msg, size_t len, uint8_t out[20])
{
	uint32_t h0 = 0x67452301u;
	uint32_t h1 = 0xEFCDAB89u;
	uint32_t h2 = 0x98BADCFEu;
	uint32_t h3 = 0x10325476u;
	uint32_t h4 = 0xC3D2E1F0u;

	uint8_t blk[128];
	size_t nblk = (len + 9 + 63) / 64;
	if (nblk > 2) nblk = 2;
	memset(blk, 0, sizeof(blk));
	if (len > 118) len = 118;
	memcpy(blk, msg, len);
	blk[len] = 0x80u;
	uint64_t bitlen = (uint64_t)len * 8ull;
	size_t end = nblk * 64;
	for (int i = 0; i < 8; i++)
		blk[end - 1 - (size_t)i] = (uint8_t)(bitlen >> (i * 8));

	for (size_t b = 0; b < nblk; b++) {
		uint32_t w[80];
		const uint8_t *p = blk + b * 64;
		for (int i = 0; i < 16; i++) {
			w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
			       ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
		}
		for (int i = 16; i < 80; i++)
			w[i] = sha1_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

		uint32_t a = h0, bb = h1, c = h2, d = h3, e = h4;
		for (int i = 0; i < 80; i++) {
			uint32_t f, k;
			if (i < 20) {
				f = (bb & c) | ((~bb) & d);
				k = 0x5A827999u;
			} else if (i < 40) {
				f = bb ^ c ^ d;
				k = 0x6ED9EBA1u;
			} else if (i < 60) {
				f = (bb & c) | (bb & d) | (c & d);
				k = 0x8F1BBCDCu;
			} else {
				f = bb ^ c ^ d;
				k = 0xCA62C1D6u;
			}
			uint32_t t = sha1_rol(a, 5) + f + e + k + w[i];
			e = d; d = c; c = sha1_rol(bb, 30); bb = a; a = t;
		}
		h0 += a; h1 += bb; h2 += c; h3 += d; h4 += e;
	}

	uint32_t hs[5] = { h0, h1, h2, h3, h4 };
	for (int i = 0; i < 5; i++) {
		out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
		out[i * 4 + 3] = (uint8_t)(hs[i]);
	}
}

static void base64_encode_20(const uint8_t in[20], char out[32])
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t oi = 0;
	for (size_t i = 0; i < 20; i += 3) {
		uint32_t v = ((uint32_t)in[i] << 16);
		if (i + 1 < 20) v |= ((uint32_t)in[i + 1] << 8);
		if (i + 2 < 20) v |= (uint32_t)in[i + 2];
		out[oi++] = tbl[(v >> 18) & 0x3Fu];
		out[oi++] = tbl[(v >> 12) & 0x3Fu];
		out[oi++] = (i + 1 < 20) ? tbl[(v >> 6) & 0x3Fu] : '=';
		out[oi++] = (i + 2 < 20) ? tbl[v & 0x3Fu] : '=';
	}
	out[oi] = '\0';
}

static void ws_make_accept(const char *client_key, char accept_out[32])
{
	static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
	char concat[112];
	int n = snprintf(concat, sizeof(concat), "%s%s", client_key, guid);
	if (n < 0) n = 0;
	if ((size_t)n >= sizeof(concat)) n = (int)sizeof(concat) - 1;
	uint8_t digest[20];
	sha1_compute((const uint8_t *)concat, (size_t)n, digest);
	base64_encode_20(digest, accept_out);
}

static void ws_mic_chan_stop_and_join(WebCastServer *srv, int chan)
{
	if (!srv)
		return;
	if (chan < 0 || chan > 3)
		return;
	__atomic_store_n(&srv->ws_mic_chan_stop[chan], 1, __ATOMIC_SEQ_CST);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_stop, 1, __ATOMIC_SEQ_CST);
	int old_fd = __atomic_load_n(&srv->ws_mic_chan_fd[chan], __ATOMIC_ACQUIRE);
	if (old_fd >= 0)
		(void)shutdown(old_fd, SHUT_RDWR);
#ifndef WAVE360_HOST_TEST
	if (srv->ws_mic_chan_thread[chan]) {
		NtWaitForSingleObjectEx(srv->ws_mic_chan_thread[chan], 0, 0, NULL);
		NtClose(srv->ws_mic_chan_thread[chan]);
		srv->ws_mic_chan_thread[chan] = 0;
	}
#else
	if (srv->ws_mic_chan_thread_started[chan]) {
		pthread_join(srv->ws_mic_chan_thread[chan], NULL);
		srv->ws_mic_chan_thread_started[chan] = false;
	}
#endif
	__atomic_store_n(&srv->ws_mic_chan_stop[chan], 0, __ATOMIC_SEQ_CST);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_stop, 0, __ATOMIC_SEQ_CST);
}

static void ws_mic_stop_and_join(WebCastServer *srv)
{
	ws_mic_chan_stop_and_join(srv, 0);
}

// Per-connection context for one phone mic WebSocket (v1.6.4). Heap-allocated
// per channel so up to 4 phones stream simultaneously; freed when its thread ends.
typedef struct WsMicCtx {
	WebCastServer *srv;
	int chan;
	int fd;
	uint32_t rate;
	uint32_t gen; // slot generation: only the current owner may release the slot
} WsMicCtx;

static void ws_mic_loop_ctx(WsMicCtx *ctx)
{
	WebCastServer *srv = ctx->srv;
	int chan = ctx->chan;
#ifndef WAVE360_HOST_TEST
	// Elevate dedicated mic receiver thread so Wi-Fi audio frames never stall
	(void)xsdk_thread_set_priority(XSDK_CURRENT_THREAD, 1, NULL);
#endif
	int fd = ctx->fd;
	uint32_t sr = ctx->rate ? ctx->rate : 24000u;
	uint8_t *rbuf = srv->ws_chan_rbuf[chan];
	const size_t rcap = sizeof(srv->ws_chan_rbuf[chan]);
	size_t rlen = 0;

	if (srv->ws_chan_pre_len[chan] > 0) {
		size_t cp = srv->ws_chan_pre_len[chan] < rcap ? srv->ws_chan_pre_len[chan] : rcap;
		memcpy(rbuf, srv->ws_chan_prebuf[chan], cp);
		rlen = cp;
		srv->ws_chan_pre_len[chan] = 0;
	}

	int idle_ms = 0;
	while (srv->running && __atomic_load_n(&srv->ws_mic_chan_stop[chan], __ATOMIC_ACQUIRE) == 0 && fd >= 0) {
		// Parse all complete RFC 6455 frames currently in rbuf
		size_t off = 0;
		bool fatal = false;
		while (rlen - off >= 2) {
			const uint8_t *p = rbuf + off;
			uint8_t op = p[0] & 0x0Fu;
			bool masked = (p[1] & 0x80u) != 0;
			uint64_t plen = p[1] & 0x7Fu;
			size_t hlen = 2;
			if (plen == 126) {
				if (rlen - off < 4) break;
				plen = ((uint64_t)p[2] << 8) | (uint64_t)p[3];
				hlen = 4;
			} else if (plen == 127) {
				if (rlen - off < 10) break;
				plen = 0;
				for (int i = 0; i < 8; i++)
					plen = (plen << 8) | (uint64_t)p[2 + i];
				hlen = 10;
			}
			if (plen > 16384u) {
				fatal = true;
				break;
			}
			size_t moff = hlen;
			if (masked) hlen += 4;
			if (rlen - off < hlen + (size_t)plen)
				break;

			uint8_t *payload = rbuf + off + hlen;
			if (masked) {
				uint8_t mk[4] = { p[moff], p[moff + 1], p[moff + 2], p[moff + 3] };
				for (size_t i = 0; i < (size_t)plen; i++)
					payload[i] ^= mk[i & 3u];
			}

			if (op == 0x2 || op == 0x0) {
				// Binary PCM S16LE mono frame -> straight to lock-free audio ring
				if (plen >= 2 && srv->audio) {
					audio_engine_karaoke_push_mic_s16le_chan(srv->audio, chan, payload, (size_t)plen / 2, sr);
					uint32_t rx = __atomic_add_fetch(&srv->ws_mic_chan_rx_pkts[chan], 1u, __ATOMIC_RELAXED);
					if (chan == 0)
						__atomic_store_n(&srv->ws_mic_rx_pkts, rx, __ATOMIC_RELAXED);
					if (rx == 1u || (rx % 20u) == 0u) {
						char jbuf[32];
						int jn = snprintf(jbuf, sizeof(jbuf), "{\"rx\":%u,\"ch\":%d}", (unsigned)rx, chan);
						if (jn > 0 && jn < 126) {
							uint8_t af[40];
							af[0] = 0x81u;
							af[1] = (uint8_t)jn;
							memcpy(af + 2, jbuf, (size_t)jn);
							(void)send_all(fd, af, 2 + (size_t)jn);
						}
					}
				}
			} else if (op == 0x9) {
				// Ping -> reply with Pong
				uint8_t pong[130];
				size_t pl = (plen > 125u) ? 125u : (size_t)plen;
				pong[0] = 0x8Au;
				pong[1] = (uint8_t)pl;
				if (pl > 0) memcpy(pong + 2, payload, pl);
				(void)send_all(fd, pong, 2 + pl);
			} else if (op == 0x8) {
				// Close frame
				uint8_t cls[2] = { 0x88u, 0x00u };
				(void)send_all(fd, cls, 2);
				fatal = true;
				break;
			}
			off += hlen + (size_t)plen;
		}
		if (fatal)
			break;
		if (off > 0) {
			if (off < rlen)
				memmove(rbuf, rbuf + off, rlen - off);
			rlen -= off;
		}
		if (rlen >= rcap)
			rlen = 0;

		struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
		int pr = poll(&pfd, 1, 25);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (pr == 0) {
			idle_ms += 25;
			// v1.6.6: disconnect only on real abandonment (10 min with zero
			// frames). Normal singing pauses, screen-off capture stalls and
			// brief Wi-Fi hiccups must never drop the mic session; the panel
			// also sends silent keepalive frames every few seconds.
			if (idle_ms > 600000) break;
			continue;
		}
		ssize_t r = recv(fd, rbuf + rlen, rcap - rlen, 0);
		if (r <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
				continue;
			break;
		}
		rlen += (size_t)r;
		idle_ms = 0;
	}

	__atomic_store_n(&srv->ws_mic_chan_fd[chan], -1, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_fd, -1, __ATOMIC_RELEASE);
	if (fd >= 0)
		close(fd);
	if (srv->audio && __atomic_load_n(&srv->ws_mic_chan_gen[chan], __ATOMIC_ACQUIRE) == ctx->gen)
		audio_engine_karaoke_mic_release(srv->audio, chan);
	__atomic_store_n(&srv->ws_mic_chan_running[chan], 0, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_running, 0, __ATOMIC_RELEASE);
	{
		char ev[64];
		snprintf(ev, sizeof(ev), "Microfone %d desconectado", chan + 1);
		wcast_set_event(srv, ev);
	}
	free(ctx);
}

#ifndef WAVE360_HOST_TEST
static uint32_t ws_mic_thread_entry(void *ctx)
{
	ws_mic_loop_ctx((WsMicCtx *)ctx);
	return 0;
}
#else
static void *ws_mic_thread_entry(void *ctx)
{
	ws_mic_loop_ctx((WsMicCtx *)ctx);
	return NULL;
}
#endif

static bool handle_ws_karaoke_upgrade(WebCastServer *srv, HttpReq *req)
{
	if (!srv->audio || !req->is_websocket || !req->ws_key[0]) {
		send_http_response(req->fd, 400, "Bad Request", "text/plain", "WebSocket required", 18);
		return false;
	}

	char sr_s[16];
	uint32_t sr = 24000u;
	if (query_param(req->query, "sr", sr_s, sizeof(sr_s))) {
		int v = atoi(sr_s);
		if (v >= 8000 && v <= 96000) sr = (uint32_t)v;
	}

	char accept_key[32];
	ws_make_accept(req->ws_key, accept_key);

	// Multi-mic (v1.6.4): each phone takes a free channel slot (0..3). A phone
	// reconnecting on the SAME slot is impossible to distinguish from a new
	// phone, so slots are simply first-come; a 5th simultaneous phone is
	// rejected cleanly instead of stealing an active singer's channel.
	int chan = audio_engine_karaoke_mic_acquire(srv->audio);
	if (chan < 0) {
		send_http_response(req->fd, 503, "Service Unavailable", "text/plain",
			"Todos os 4 microfones estao ocupados. Desligue um celular e tente de novo.", 74);
		return false;
	}
	// A reconnecting phone may land on a slot whose old thread is dying:
	// stop/join that slot BEFORE the handshake completes.
	ws_mic_chan_stop_and_join(srv, chan);
	// The dying thread above releases the engine slot on exit, racing the
	// acquire just made. Re-mark THIS slot as ours (and bump its generation)
	// after the join, before any new thread can use it.
	if (!audio_engine_karaoke_mic_reserve_chan(srv->audio, chan)) {
		send_http_response(req->fd, 503, "Service Unavailable", "text/plain",
			"Microfone temporariamente ocupado. Tente de novo.", 46);
		return false;
	}
	uint32_t gen = __atomic_add_fetch(&srv->ws_mic_chan_gen[chan], 1u, __ATOMIC_SEQ_CST);

	char resp[256];
	int n = snprintf(resp, sizeof(resp),
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Accept: %s\r\n\r\n",
		accept_key);
	if (n <= 0 || !send_all(req->fd, resp, (size_t)n)) {
		audio_engine_karaoke_mic_release(srv->audio, chan);
		return false;
	}

	wcast_set_nodelay(req->fd);
	wcast_set_nonblock(req->fd);
	srv->ws_mic_chan_rate[chan] = sr;
	if (chan == 0)
		srv->ws_mic_rate = sr;
	srv->ws_chan_pre_len[chan] = 0;
	if (req->pre_pos < req->pre_len) {
		size_t av = req->pre_len - req->pre_pos;
		if (av > sizeof(srv->ws_chan_prebuf[chan])) av = sizeof(srv->ws_chan_prebuf[chan]);
		memcpy(srv->ws_chan_prebuf[chan], req->prebuf + req->pre_pos, av);
		srv->ws_chan_pre_len[chan] = av;
	}
	WsMicCtx *ctx = (WsMicCtx *)calloc(1, sizeof(WsMicCtx));
	if (!ctx) {
		audio_engine_karaoke_mic_release(srv->audio, chan);
		return false;
	}
	ctx->srv = srv;
	ctx->chan = chan;
	ctx->fd = req->fd;
	ctx->rate = sr;
	ctx->gen = gen;
	__atomic_store_n(&srv->ws_mic_chan_stop[chan], 0, __ATOMIC_SEQ_CST);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_stop, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n(&srv->ws_mic_chan_rx_pkts[chan], 0u, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_rx_pkts, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&srv->ws_mic_chan_fd[chan], req->fd, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_fd, req->fd, __ATOMIC_RELEASE);
	__atomic_store_n(&srv->ws_mic_chan_running[chan], 1, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&srv->ws_mic_running, 1, __ATOMIC_RELEASE);

#ifndef WAVE360_HOST_TEST
	// Dedicated Core 2 / HW thread 5 (128 KB stack) for real-time mic WebSocket
	NTSTATUS st = xsdk_thread_create_on(&srv->ws_mic_chan_thread[chan], 128 * 1024, ws_mic_thread_entry, ctx, 5);
	if (!NT_SUCCESS(st)) {
		free(ctx);
		audio_engine_karaoke_mic_release(srv->audio, chan);
		__atomic_store_n(&srv->ws_mic_chan_fd[chan], -1, __ATOMIC_RELEASE);
		if (chan == 0)
			__atomic_store_n(&srv->ws_mic_fd, -1, __ATOMIC_RELEASE);
		__atomic_store_n(&srv->ws_mic_chan_running[chan], 0, __ATOMIC_RELEASE);
		if (chan == 0)
			__atomic_store_n(&srv->ws_mic_running, 0, __ATOMIC_RELEASE);
		return false;
	}
#else
	if (pthread_create(&srv->ws_mic_chan_thread[chan], NULL, ws_mic_thread_entry, ctx) != 0) {
		free(ctx);
		audio_engine_karaoke_mic_release(srv->audio, chan);
		__atomic_store_n(&srv->ws_mic_chan_fd[chan], -1, __ATOMIC_RELEASE);
		if (chan == 0)
			__atomic_store_n(&srv->ws_mic_fd, -1, __ATOMIC_RELEASE);
		__atomic_store_n(&srv->ws_mic_chan_running[chan], 0, __ATOMIC_RELEASE);
		if (chan == 0)
			__atomic_store_n(&srv->ws_mic_running, 0, __ATOMIC_RELEASE);
		return false;
	}
	srv->ws_mic_chan_thread_started[chan] = true;
#endif
	{
		char ev[80];
		snprintf(ev, sizeof(ev), "Microfone %d AO VIVO (WebSocket)", chan + 1);
		wcast_set_event(srv, ev);
	}
	return true;
}

static void handle_api_karaoke_config(WebCastServer *srv, HttpReq *req)
{
	char v[32];
	if (query_param(req->query, "en", v, sizeof(v)))
		audio_engine_karaoke_set_enabled(srv->audio, atoi(v) != 0);
	if (query_param(req->query, "mvol", v, sizeof(v)))
		audio_engine_karaoke_set_music_vol(srv->audio, (float)atoi(v) / 100.0f);
	if (query_param(req->query, "micvol", v, sizeof(v)))
		audio_engine_karaoke_set_mic_vol(srv->audio, (float)atoi(v) / 100.0f);
	if (query_param(req->query, "vcut", v, sizeof(v)))
		audio_engine_karaoke_set_vocal_cut(srv->audio, atoi(v));
	if (query_param(req->query, "echo", v, sizeof(v)))
		audio_engine_karaoke_set_echo(srv->audio, atoi(v));
	if (query_param(req->query, "acc", v, sizeof(v)))
		audio_engine_karaoke_set_accomp(srv->audio, atoi(v) != 0);
	if (query_param(req->query, "duck", v, sizeof(v)))
		audio_engine_karaoke_set_duck(srv->audio, atoi(v) != 0);
	if (query_param(req->query, "duckdepth", v, sizeof(v)))
		audio_engine_karaoke_set_duck_depth(srv->audio, atoi(v));
	if (query_param(req->query, "sens", v, sizeof(v)))
		audio_engine_karaoke_set_sensitivity(srv->audio, atoi(v));
	if (query_param(req->query, "mshift", v, sizeof(v)))
		audio_engine_karaoke_set_music_shift(srv->audio, atoi(v));
	if (query_param(req->query, "micvol1", v, sizeof(v)))
		audio_engine_karaoke_set_mic_chan_vol(srv->audio, 1, (float)atoi(v) / 100.0f);
	if (query_param(req->query, "micvol2", v, sizeof(v)))
		audio_engine_karaoke_set_mic_chan_vol(srv->audio, 2, (float)atoi(v) / 100.0f);
	if (query_param(req->query, "micvol3", v, sizeof(v)))
		audio_engine_karaoke_set_mic_chan_vol(srv->audio, 3, (float)atoi(v) / 100.0f);
	if (query_param(req->query, "lang", v, sizeof(v))) {
		WebCastCommand c;
		memset(&c, 0, sizeof(c));
		c.type = WCAST_CMD_SET_LANGUAGE;
		c.ival = atoi(v);
		wcast_push_cmd(srv, &c);
	}
	if (query_param(req->query, "ui", v, sizeof(v))) {
		WebCastCommand c;
		memset(&c, 0, sizeof(c));
		c.type = (atoi(v) != 0) ? WCAST_CMD_OPEN_KARAOKE : WCAST_CMD_CLOSE_KARAOKE;
		wcast_push_cmd(srv, &c);
		wcast_set_event(srv, (atoi(v) != 0) ? "Karaokê ativado pelo celular" : "Karaokê fechado");
	}
	send_json(req->fd, 200, "{\"ok\":true}");
}

static void handle_api_lyrics_get(WebCastServer *srv, int fd)
{
	if (!srv->lyrics) {
		send_json(fd, 200, "{\"state\":0,\"synced\":false,\"count\":0,\"source\":\"\",\"status\":\"Indisponivel\",\"text\":\"\"}");
		return;
	}
	LyricsSnapshot ls;
	lyrics_get_snapshot(srv->lyrics, &ls);
	char *raw = (char *)malloc(32768);
	char *esc = (char *)malloc(65536);
	char *out = (char *)malloc(67584);
	if (!raw || !esc || !out) {
		free(raw); free(esc); free(out);
		send_json(fd, 500, "{\"ok\":false}");
		return;
	}
	lyrics_get_raw_text(srv->lyrics, raw, 32768);
		json_escape(raw, esc, 65536);
		char src_j[64], st_j[192];
		json_escape(ls.source, src_j, sizeof(src_j));
		json_escape(ls.status_text, st_j, sizeof(st_j));
		int lyr_st = ls.fetching ? 1 : (ls.loaded ? 2 : 0);
		snprintf(out, 67584,
			"{\"state\":%d,\"synced\":%s,\"count\":%d,\"source\":\"%s\",\"status\":\"%s\",\"text\":\"%s\"}",
			lyr_st, ls.synced ? "true" : "false", ls.line_count, src_j, st_j, esc);
	send_json(fd, 200, out);
	free(raw);
	free(esc);
	free(out);
}

static void handle_api_lyrics_save(WebCastServer *srv, HttpReq *req)
{
	if (!srv->lyrics) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"sem modulo de letras\"}");
		return;
	}
	size_t len = req->content_length;
	if (len == 0 || len > 65536) {
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"letra vazia ou grande demais\"}");
		return;
	}
	char *buf = (char *)malloc(len + 1);
	if (!buf) {
		send_json(req->fd, 500, "{\"ok\":false,\"err\":\"oom\"}");
		return;
	}
	ssize_t got = req_read_body(req, buf, len);
	if (got <= 0) {
		free(buf);
		send_json(req->fd, 400, "{\"ok\":false,\"err\":\"leitura falhou\"}");
		return;
	}
	buf[got] = '\0';

	char save_s[8], src[32];
		bool do_save = !(query_param(req->query, "save", save_s, sizeof(save_s)) && strcmp(save_s, "0") == 0);
		if (!query_param(req->query, "src", src, sizeof(src)) || !src[0])
			snprintf(src, sizeof(src), "Celular");

		AudioSnapshot as;
		memset(&as, 0, sizeof(as));
		if (srv->audio)
			audio_engine_get_snapshot(srv->audio, &as);
		char saved_path[LYRICS_PATH_MAX] = { 0 };
		bool ok = lyrics_set_raw_text(srv->lyrics, as.current_path, as.title, as.artist,
			buf, (size_t)got, src, do_save, saved_path, sizeof(saved_path));
		free(buf);

		LyricsSnapshot ls;
		lyrics_get_snapshot(srv->lyrics, &ls);
		wcast_set_event(srv, "Letra recebida (%s)", src);

		char resp[256];
		snprintf(resp, sizeof(resp),
			"{\"ok\":%s,\"count\":%d,\"synced\":%s,\"saved\":%s}",
			ok ? "true" : "false", ls.line_count,
			ls.synced ? "true" : "false",
			saved_path[0] ? "true" : "false");
		send_json(req->fd, 200, resp);
	}

	static void handle_api_lyrics_search(WebCastServer *srv, HttpReq *req)
	{
		if (!srv->lyrics) {
			send_json(req->fd, 500, "{\"ok\":false}");
			return;
		}
		char q[192] = { 0 };
		query_param(req->query, "q", q, sizeof(q));
		AudioSnapshot as;
		memset(&as, 0, sizeof(as));
		if (srv->audio)
			audio_engine_get_snapshot(srv->audio, &as);
		lyrics_request_online_search(srv->lyrics, as.current_path, as.title, as.artist, q[0] ? q : NULL);
		wcast_set_event(srv, "Buscando letra online...");
		send_json(req->fd, 200, "{\"ok\":true}");
	}

// ---------------------------------------------------------------------------
// UPnP / DLNA MediaRenderer HTTP + SOAP handlers
// ---------------------------------------------------------------------------
static void handle_dlna_device_xml(WebCastServer *srv, int fd)
{
	char uuid[64];
	pthread_mutex_lock(&srv->lock);
	snprintf(uuid, sizeof(uuid), "%s", srv->uuid);
	pthread_mutex_unlock(&srv->lock);

	char xml[2048];
	int n = snprintf(xml, sizeof(xml),
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
		"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
		"<specVersion><major>1</major><minor>0</minor></specVersion>"
		"<device>"
		"<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
		"<friendlyName>Celestrino 360</friendlyName>"
		"<manufacturer>Joao Vitor Celestrino</manufacturer>"
			"<modelName>Celestrino 360</modelName>"
			"<modelNumber>1.6.6</modelNumber>"
			"<UDN>uuid:%s</UDN>"
		"<dlna:X_DLNADOC xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">DMR-1.50</dlna:X_DLNADOC>"
		"<serviceList>"
		"<service>"
		"<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
		"<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
		"<SCPDURL>/dlna/avt.xml</SCPDURL>"
		"<controlURL>/dlna/avt_ctrl</controlURL>"
		"<eventSubURL>/dlna/avt_evt</eventSubURL>"
		"</service>"
		"<service>"
		"<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
		"<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
		"<SCPDURL>/dlna/rc.xml</SCPDURL>"
		"<controlURL>/dlna/rc_ctrl</controlURL>"
		"<eventSubURL>/dlna/rc_evt</eventSubURL>"
		"</service>"
		"<service>"
		"<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>"
		"<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
		"<SCPDURL>/dlna/cm.xml</SCPDURL>"
		"<controlURL>/dlna/cm_ctrl</controlURL>"
		"<eventSubURL>/dlna/cm_evt</eventSubURL>"
		"</service>"
		"</serviceList>"
		"</device></root>",
		uuid);
	send_http_response(fd, 200, "OK", "text/xml; charset=utf-8", xml, (size_t)n);
}

static void send_soap_reply(int fd, const char *service_urn, const char *action, const char *inner_xml)
{
	char body[3072];
	int n = snprintf(body, sizeof(body),
		"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
		"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
		"s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
		"<s:Body><u:%sResponse xmlns:u=\"%s\">%s</u:%sResponse></s:Body></s:Envelope>",
		action, service_urn, inner_xml ? inner_xml : "", action);
	send_http_response(fd, 200, "OK", "text/xml; charset=\"utf-8\"", body, (size_t)n);
}

static void handle_dlna_soap(WebCastServer *srv, HttpReq *req, int service_kind)
{
	// Read SOAP body (cap 16 KB)
	size_t blen = req->content_length;
	if (blen > 16384) blen = 16384;
	char *body = (char *)calloc(1, blen + 1);
	if (!body) {
		send_http_response(req->fd, 500, "Error", "text/plain", "oom", 3);
		return;
	}
	if (blen > 0)
		(void)req_read_body(req, body, blen);

	const char *act = strchr(req->soap_action, '#');
	act = act ? (act + 1) : req->soap_action;

	if (service_kind == 0) {
		// AVTransport
		const char *urn = "urn:schemas-upnp-org:service:AVTransport:1";
		if (strcmp(act, "SetAVTransportURI") == 0) {
			char uri[BROWSER_MAX_PATH] = { 0 };
			char meta[1024] = { 0 };
			char title[META_TEXT_MAX] = { 0 };
			char artist[META_TEXT_MAX] = { 0 };
			char album[META_TEXT_MAX] = { 0 };
			xml_extract_tag(body, "CurrentURI", uri, sizeof(uri));
			xml_extract_tag(body, "CurrentURIMetaData", meta, sizeof(meta));
			if (meta[0]) {
				xml_extract_tag(meta, "title", title, sizeof(title));
				xml_extract_tag(meta, "artist", artist, sizeof(artist));
				if (!artist[0]) xml_extract_tag(meta, "creator", artist, sizeof(artist));
				xml_extract_tag(meta, "album", album, sizeof(album));
			}
			pthread_mutex_lock(&srv->lock);
			snprintf(srv->dlna_uri, sizeof(srv->dlna_uri), "%s", uri);
			snprintf(srv->dlna_meta, sizeof(srv->dlna_meta), "%s", meta);
			snprintf(srv->dlna_title, sizeof(srv->dlna_title), "%s", title);
			snprintf(srv->dlna_artist, sizeof(srv->dlna_artist), "%s", artist);
			snprintf(srv->dlna_album, sizeof(srv->dlna_album), "%s", album);
			pthread_mutex_unlock(&srv->lock);
			send_soap_reply(req->fd, urn, "SetAVTransportURI", "");
		} else if (strcmp(act, "Play") == 0) {
			AudioSnapshot as;
			audio_engine_get_snapshot(srv->audio, &as);
			char uri[BROWSER_MAX_PATH], title[META_TEXT_MAX], artist[META_TEXT_MAX], album[META_TEXT_MAX];
			pthread_mutex_lock(&srv->lock);
			snprintf(uri, sizeof(uri), "%s", srv->dlna_uri);
			snprintf(title, sizeof(title), "%s", srv->dlna_title);
			snprintf(artist, sizeof(artist), "%s", srv->dlna_artist);
			snprintf(album, sizeof(album), "%s", srv->dlna_album);
			pthread_mutex_unlock(&srv->lock);

			if (as.state == AUDIO_STATE_PAUSED && (!uri[0] || strcmp(as.current_path, uri) == 0)) {
				audio_engine_set_paused(srv->audio, false);
			} else if (uri[0]) {
				audio_engine_play_url(srv->audio, uri,
					title[0] ? title : "Áudio DLNA (Celular)",
					artist[0] ? artist : "DLNA / AirMusic / BubbleUPnP",
					album[0] ? album : "Celestrino 360 DLNA");
				pthread_mutex_lock(&srv->lock);
				srv->dlna_count++;
				pthread_mutex_unlock(&srv->lock);
				wcast_set_event(srv, "DLNA: %s", title[0] ? title : "Áudio ao vivo");
			}
			send_soap_reply(req->fd, urn, "Play", "");
		} else if (strcmp(act, "Pause") == 0) {
			audio_engine_set_paused(srv->audio, true);
			send_soap_reply(req->fd, urn, "Pause", "");
		} else if (strcmp(act, "Stop") == 0) {
			audio_engine_stop(srv->audio);
			send_soap_reply(req->fd, urn, "Stop", "");
		} else if (strcmp(act, "GetTransportInfo") == 0) {
			AudioSnapshot as;
			audio_engine_get_snapshot(srv->audio, &as);
			const char *st = "STOPPED";
			if (as.state == AUDIO_STATE_PLAYING) st = "PLAYING";
			else if (as.state == AUDIO_STATE_PAUSED) st = "PAUSED_PLAYBACK";
			else if (as.state == AUDIO_STATE_LOADING) st = "TRANSITIONING";
			char inner[256];
			snprintf(inner, sizeof(inner),
				"<CurrentTransportState>%s</CurrentTransportState>"
				"<CurrentTransportStatus>OK</CurrentTransportStatus>"
				"<CurrentSpeed>1</CurrentSpeed>", st);
			send_soap_reply(req->fd, urn, "GetTransportInfo", inner);
		} else if (strcmp(act, "GetPositionInfo") == 0) {
			AudioSnapshot as;
			audio_engine_get_snapshot(srv->audio, &as);
			char rel[16], dur[16], uri_x[BROWSER_MAX_PATH * 2];
			format_dlna_hms(as.position_sec, rel, sizeof(rel));
			format_dlna_hms(as.duration_sec, dur, sizeof(dur));
			pthread_mutex_lock(&srv->lock);
			xml_escape(srv->dlna_uri, uri_x, sizeof(uri_x));
			pthread_mutex_unlock(&srv->lock);
			char inner[1536];
			snprintf(inner, sizeof(inner),
				"<Track>1</Track><TrackDuration>%s</TrackDuration>"
				"<TrackMetaData></TrackMetaData><TrackURI>%s</TrackURI>"
				"<RelTime>%s</RelTime><AbsTime>%s</AbsTime>"
				"<RelCount>2147483647</RelCount><AbsCount>2147483647</AbsCount>",
				dur, uri_x, rel, rel);
			send_soap_reply(req->fd, urn, "GetPositionInfo", inner);
		} else if (strcmp(act, "GetMediaInfo") == 0) {
			AudioSnapshot as;
			audio_engine_get_snapshot(srv->audio, &as);
			char dur[16], uri_x[BROWSER_MAX_PATH * 2];
			format_dlna_hms(as.duration_sec, dur, sizeof(dur));
			pthread_mutex_lock(&srv->lock);
			xml_escape(srv->dlna_uri, uri_x, sizeof(uri_x));
			pthread_mutex_unlock(&srv->lock);
			char inner[1536];
			snprintf(inner, sizeof(inner),
				"<NrTracks>1</NrTracks><MediaDuration>%s</MediaDuration>"
				"<CurrentURI>%s</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>"
				"<NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
				"<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
				"<WriteStatus>NOT_IMPLEMENTED</WriteStatus>",
				dur, uri_x);
			send_soap_reply(req->fd, urn, "GetMediaInfo", inner);
		} else if (strcmp(act, "GetCurrentTransportActions") == 0) {
			send_soap_reply(req->fd, urn, "GetCurrentTransportActions", "<Actions>Play,Pause,Stop</Actions>");
		} else {
			send_soap_reply(req->fd, urn, act[0] ? act : "Action", "");
		}
	} else if (service_kind == 1) {
		// RenderingControl
		const char *urn = "urn:schemas-upnp-org:service:RenderingControl:1";
		if (strcmp(act, "GetVolume") == 0) {
			AudioSnapshot as;
			audio_engine_get_snapshot(srv->audio, &as);
			char inner[64];
			snprintf(inner, sizeof(inner), "<CurrentVolume>%d</CurrentVolume>", (int)(as.volume * 100.0f + 0.5f));
			send_soap_reply(req->fd, urn, "GetVolume", inner);
		} else if (strcmp(act, "SetVolume") == 0) {
			char v_s[16];
			if (xml_extract_tag(body, "DesiredVolume", v_s, sizeof(v_s))) {
				float vf = (float)atoi(v_s) / 100.0f;
				audio_engine_set_volume(srv->audio, vf);
				srv->dlna_muted = (vf <= 0.001f);
			}
			send_soap_reply(req->fd, urn, "SetVolume", "");
		} else if (strcmp(act, "GetMute") == 0) {
			char inner[64];
			snprintf(inner, sizeof(inner), "<CurrentMute>%d</CurrentMute>", srv->dlna_muted ? 1 : 0);
			send_soap_reply(req->fd, urn, "GetMute", inner);
		} else if (strcmp(act, "SetMute") == 0) {
			char m_s[16];
			if (xml_extract_tag(body, "DesiredMute", m_s, sizeof(m_s))) {
				bool want_mute = (m_s[0] == '1' || tolower((unsigned char)m_s[0]) == 't');
				if (want_mute && !srv->dlna_muted) {
					AudioSnapshot as;
					audio_engine_get_snapshot(srv->audio, &as);
					srv->dlna_pre_mute_vol = as.volume > 0.05f ? as.volume : 0.85f;
					audio_engine_set_volume(srv->audio, 0.0f);
					srv->dlna_muted = true;
				} else if (!want_mute && srv->dlna_muted) {
					audio_engine_set_volume(srv->audio, srv->dlna_pre_mute_vol > 0.05f ? srv->dlna_pre_mute_vol : 0.85f);
					srv->dlna_muted = false;
				}
			}
			send_soap_reply(req->fd, urn, "SetMute", "");
		} else {
			send_soap_reply(req->fd, urn, act[0] ? act : "Action", "");
		}
	} else {
		// ConnectionManager
		const char *urn = "urn:schemas-upnp-org:service:ConnectionManager:1";
		if (strcmp(act, "GetProtocolInfo") == 0) {
			char inner[1024];
			snprintf(inner, sizeof(inner), "<Source></Source><Sink>%s</Sink>", g_dlna_sink_protocols);
			send_soap_reply(req->fd, urn, "GetProtocolInfo", inner);
		} else if (strcmp(act, "GetCurrentConnectionIDs") == 0) {
			send_soap_reply(req->fd, urn, "GetCurrentConnectionIDs", "<ConnectionIDs>0</ConnectionIDs>");
		} else {
			send_soap_reply(req->fd, urn, act[0] ? act : "Action", "");
		}
	}
	free(body);
}

static void handle_http_client(WebCastServer *srv, int cfd)
{
	HttpReq req;
	if (!req_read_headers(cfd, &req)) {
		close(cfd);
		return;
	}

	if (strcmp(req.method, "OPTIONS") == 0) {
		static const char opt[] =
			"HTTP/1.1 204 No Content\r\n"
			"Access-Control-Allow-Origin: *\r\n"
			"Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
			"Access-Control-Allow-Headers: *\r\n"
			"Connection: close\r\n\r\n";
		(void)send_all(cfd, opt, sizeof(opt) - 1);
		close(cfd);
		return;
	}

	if (strcmp(req.method, "SUBSCRIBE") == 0 || strcmp(req.method, "UNSUBSCRIBE") == 0) {
		static const char sub[] =
			"HTTP/1.1 200 OK\r\n"
			"SID: uuid:celestrino-evt-1\r\n"
			"TIMEOUT: Second-1800\r\n"
			"Content-Length: 0\r\n"
			"Connection: close\r\n\r\n";
		(void)send_all(cfd, sub, sizeof(sub) - 1);
		close(cfd);
		return;
	}

	if (strcmp(req.path, "/") == 0 || strcmp(req.path, "/index.html") == 0) {
		send_http_response(cfd, 200, "OK", "text/html; charset=utf-8", g_web_ui_html, sizeof(g_web_ui_html) - 1);
	} else if (strcmp(req.path, "/karaoke-worklet.js") == 0) {
		send_http_response(cfd, 200, "OK", "application/javascript; charset=utf-8",
			g_karaoke_worklet_js, sizeof(g_karaoke_worklet_js) - 1);
	} else if (strcmp(req.path, "/api/status") == 0) {
		handle_api_status(srv, cfd);
	} else if (strcmp(req.path, "/api/art.bmp") == 0) {
		handle_api_art_bmp(srv, cfd);
	} else if (strcmp(req.path, "/api/cmd") == 0) {
		handle_api_cmd(srv, &req);
	} else if (strcmp(req.path, "/api/cast") == 0) {
		handle_api_cast(srv, &req);
	} else if (strcmp(req.path, "/api/live/start") == 0) {
		handle_api_live_start(srv, &req);
	} else if (strcmp(req.path, "/api/live/chunk") == 0) {
		handle_api_live_chunk(srv, &req);
	} else if (strcmp(req.path, "/api/live/stop") == 0) {
		audio_engine_live_stop(srv->audio);
		send_json(cfd, 200, "{\"ok\":true}");
	} else if (strcmp(req.path, "/api/stream_url") == 0) {
		handle_api_stream_url(srv, &req);
	} else if (strcmp(req.path, "/api/upload") == 0) {
		handle_api_upload(srv, &req);
	} else if (strcmp(req.path, "/api/upload_cover") == 0) {
		handle_api_upload_cover(srv, &req);
	} else if (strcmp(req.path, "/api/playlists") == 0) {
		handle_api_playlists(srv, cfd);
	} else if (strcmp(req.path, "/api/playlist") == 0) {
		handle_api_playlist_tracks(srv, &req);
	} else if (strcmp(req.path, "/api/files") == 0) {
		handle_api_files(srv, &req);
	} else if (strcmp(req.path, "/ws/karaoke") == 0) {
		if (handle_ws_karaoke_upgrade(srv, &req))
			return; // socket ownership moved to dedicated ws_mic_thread
	} else if (strcmp(req.path, "/api/karaoke/mic") == 0) {
		handle_api_karaoke_mic(srv, &req);
	} else if (strcmp(req.path, "/api/karaoke/mic_stop") == 0) {
		int schan = 0;
		char sch_s[8];
		if (query_param(req.query, "chan", sch_s, sizeof(sch_s))) {
			int v = atoi(sch_s);
			if (v >= 0 && v <= 3) schan = v;
		}
		ws_mic_chan_stop_and_join(srv, schan);
		audio_engine_karaoke_mic_release(srv->audio, schan);
		{
			char ev[64];
			snprintf(ev, sizeof(ev), "Microfone %d desligado", schan + 1);
			wcast_set_event(srv, ev);
		}
		send_json(cfd, 200, "{\"ok\":true}");
	} else if (strcmp(req.path, "/api/karaoke/config") == 0) {
		handle_api_karaoke_config(srv, &req);
	} else if (strcmp(req.path, "/api/lyrics") == 0) {
		handle_api_lyrics_get(srv, cfd);
	} else if (strcmp(req.path, "/api/lyrics/save") == 0) {
		handle_api_lyrics_save(srv, &req);
	} else if (strcmp(req.path, "/api/lyrics/search") == 0) {
		handle_api_lyrics_search(srv, &req);
	} else if (strcmp(req.path, "/dlna/device.xml") == 0) {
		handle_dlna_device_xml(srv, cfd);
	} else if (strcmp(req.path, "/dlna/avt.xml") == 0) {
		send_http_response(cfd, 200, "OK", "text/xml; charset=utf-8", g_dlna_avt_xml, sizeof(g_dlna_avt_xml) - 1);
	} else if (strcmp(req.path, "/dlna/rc.xml") == 0) {
		send_http_response(cfd, 200, "OK", "text/xml; charset=utf-8", g_dlna_rc_xml, sizeof(g_dlna_rc_xml) - 1);
	} else if (strcmp(req.path, "/dlna/cm.xml") == 0) {
		send_http_response(cfd, 200, "OK", "text/xml; charset=utf-8", g_dlna_cm_xml, sizeof(g_dlna_cm_xml) - 1);
	} else if (strcmp(req.path, "/dlna/avt_ctrl") == 0) {
		handle_dlna_soap(srv, &req, 0);
	} else if (strcmp(req.path, "/dlna/rc_ctrl") == 0) {
		handle_dlna_soap(srv, &req, 1);
	} else if (strcmp(req.path, "/dlna/cm_ctrl") == 0) {
		handle_dlna_soap(srv, &req, 2);
	} else {
		send_http_response(cfd, 404, "Not Found", "text/plain", "Not Found", 9);
	}

	close(cfd);
}

// ---------------------------------------------------------------------------
// Main WebCast + SSDP server thread (HW thread 1 on Xbox 360)
// ---------------------------------------------------------------------------
static int open_http_listener(uint16_t preferred_port, uint16_t *out_port)
{
	uint16_t candidates[4] = { preferred_port, 8080, 8081, 8888 };
	for (int i = 0; i < 4; i++) {
		uint16_t p = candidates[i];
		if (p == 0) continue;
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) continue;
		int reuse = 1;
		(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_ANY);
		sa.sin_port = htons(p);
		if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(fd, 8) == 0) {
			wcast_set_nonblock(fd);
			*out_port = p;
			return fd;
		}
		close(fd);
	}
	return -1;
}

static void wcast_server_loop(WebCastServer *srv)
{
	srv->http_fd = open_http_listener(srv->preferred_port, &srv->bound_port);
	if (srv->http_fd < 0) {
		wcast_set_event(srv, "Erro ao abrir porta HTTP");
		srv->running = 0;
		return;
	}

	srv->ssdp_fd = open_ssdp_socket();
	pthread_mutex_lock(&srv->lock);
	srv->ssdp_ok = (srv->ssdp_fd >= 0);
	pthread_mutex_unlock(&srv->lock);

	wcast_refresh_net(srv);
	if (srv->ssdp_fd >= 0)
		ssdp_send_notify(srv, true);

	int net_tick = 0;
	int ssdp_tick = 0;

	while (srv->running) {
		struct pollfd pfds[2];
		int nfds = 0;
		pfds[nfds].fd = srv->http_fd;
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		nfds++;

		int ssdp_idx = -1;
		if (srv->ssdp_fd >= 0) {
			ssdp_idx = nfds;
			pfds[nfds].fd = srv->ssdp_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		int pr = poll(pfds, (nfds_t)nfds, 100); // v1.6.6: 100 ms (was 30) - cooler idle loop, panel latency unchanged
		if (pr > 0) {
			if (ssdp_idx >= 0 && (pfds[ssdp_idx].revents & POLLIN)) {
				ssdp_handle_incoming(srv);
			}
			if (pfds[0].revents & POLLIN) {
				struct sockaddr_in peer;
				socklen_t plen = sizeof(peer);
				int cfd = accept(srv->http_fd, (struct sockaddr *)&peer, &plen);
				if (cfd >= 0) {
					wcast_set_nodelay(cfd);
					wcast_set_nonblock(cfd);
					pthread_mutex_lock(&srv->lock);
					srv->active_clients++;
					pthread_mutex_unlock(&srv->lock);
					handle_http_client(srv, cfd);
					pthread_mutex_lock(&srv->lock);
					if (srv->active_clients > 0) srv->active_clients--;
					pthread_mutex_unlock(&srv->lock);
				}
			}
		} else if (pr < 0 && errno != EINTR) {
			wcast_sleep_ms(20);
		}

		net_tick++;
		if (net_tick >= 20) { // ~2s at 100ms loop (v1.6.6)
			net_tick = 0;
			wcast_refresh_net(srv);
		}
		ssdp_tick++;
		if (ssdp_tick >= 150) { // ~15s periodic SSDP alive announcement at 100ms loop (v1.6.6)
			ssdp_tick = 0;
			if (srv->ssdp_fd >= 0)
				ssdp_send_notify(srv, true);
		}
	}

	if (srv->ssdp_fd >= 0) {
		ssdp_send_notify(srv, false);
		close(srv->ssdp_fd);
		srv->ssdp_fd = -1;
	}
	if (srv->http_fd >= 0) {
		close(srv->http_fd);
		srv->http_fd = -1;
	}
}

#ifndef WAVE360_HOST_TEST
static uint32_t wcast_thread_entry(void *ctx)
{
	wcast_server_loop((WebCastServer *)ctx);
	return 0;
}
#else
static void *wcast_thread_entry(void *ctx)
{
	wcast_server_loop((WebCastServer *)ctx);
	return NULL;
}
#endif

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
WebCastServer *web_cast_create(AudioEngine *audio)
{
	WebCastServer *srv = (WebCastServer *)calloc(1, sizeof(WebCastServer));
	if (!srv)
		return NULL;
	srv->audio = audio;
	srv->http_fd = -1;
	srv->ssdp_fd = -1;
	srv->ws_mic_fd = -1;
	for (int c = 0; c < 4; c++)
		srv->ws_mic_chan_fd[c] = -1;
	srv->dlna_pre_mute_vol = 0.85f;
	pthread_mutex_init(&srv->lock, NULL);
	snprintf(srv->last_event, sizeof(srv->last_event), "Aguardando conexão do celular");
	return srv;
}

static void free_pl_snap_locked(WebCastServer *srv)
{
	for (int i = 0; i < srv->pl_snap_count; i++) {
		free(srv->pl_snap[i].tracks);
		srv->pl_snap[i].tracks = NULL;
		srv->pl_snap[i].track_count = 0;
	}
	srv->pl_snap_count = 0;
}

void web_cast_destroy(WebCastServer *srv)
{
	if (!srv)
		return;
	web_cast_stop(srv);
	pthread_mutex_lock(&srv->lock);
	free_pl_snap_locked(srv);
	pthread_mutex_unlock(&srv->lock);
	pthread_mutex_destroy(&srv->lock);
	free(srv);
}

void web_cast_set_drives(WebCastServer *srv, const FtpDriveMap *drives, int count)
{
	if (!srv)
		return;
	pthread_mutex_lock(&srv->lock);
	if (count > FTP_MAX_DRIVES) count = FTP_MAX_DRIVES;
	if (count < 0) count = 0;
	srv->drive_count = count;
	for (int i = 0; i < count; i++)
		srv->drives[i] = drives[i];
	pthread_mutex_unlock(&srv->lock);
}

void web_cast_set_lyrics(WebCastServer *srv, LyricsStore *lyrics)
{
	if (!srv)
		return;
	srv->lyrics = lyrics;
}

void web_cast_update_ui_state(
	WebCastServer *srv, bool shuffle, int repeat_mode, int layout_mode, const char *active_drive_label,
	int lang, int heat_sec, int heat_level)
{
	if (!srv)
		return;
	pthread_mutex_lock(&srv->lock);
	srv->ui_shuffle = shuffle;
	srv->ui_repeat = repeat_mode;
	srv->ui_layout = layout_mode;
	snprintf(srv->ui_drive_label, sizeof(srv->ui_drive_label), "%s", active_drive_label ? active_drive_label : "");
	srv->ui_lang = (lang == 1) ? 1 : 0;
	srv->ui_heat_sec = heat_sec;
	srv->ui_heat_level = heat_level;
	pthread_mutex_unlock(&srv->lock);
}

// v1.6.6: language persistence in Wave360_Lang.txt on the active drive root.
// Filename is NEVER translated. Default PT(0) when missing/unreadable.
void web_cast_set_config_drive(WebCastServer *srv, const char *native_root)
{
	if (!srv || !native_root)
		return;
	pthread_mutex_lock(&srv->lock);
	snprintf(srv->config_drive_root, sizeof(srv->config_drive_root), "%s", native_root);
	pthread_mutex_unlock(&srv->lock);
}

static void wcast_lang_path(WebCastServer *srv, char *out, size_t cap)
{
	const char *root = srv->config_drive_root[0] ? srv->config_drive_root : "usb0:/";
	snprintf(out, cap, "%sWave360_Lang.txt", root);
}

int web_cast_load_language(WebCastServer *srv)
{
	if (!srv)
		return 0;
	char path[64];
	pthread_mutex_lock(&srv->lock);
	wcast_lang_path(srv, path, sizeof(path));
	pthread_mutex_unlock(&srv->lock);
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	char buf[16] = "";
	if (!fgets(buf, sizeof(buf), f)) { fclose(f); return 0; }
	fclose(f);
	return (strstr(buf, "EN") != NULL) ? 1 : 0;
}

bool web_cast_save_language(WebCastServer *srv, int lang)
{
	if (!srv)
		return false;
	char path[64];
	pthread_mutex_lock(&srv->lock);
	wcast_lang_path(srv, path, sizeof(path));
	pthread_mutex_unlock(&srv->lock);
	FILE *f = fopen(path, "w");
	if (!f)
		return false;
	fputs(lang == 1 ? "EN\n" : "PT\n", f);
	fclose(f);
	return true;
}

void web_cast_update_playlists(WebCastServer *srv, const PlaylistStore *ps)
{
	if (!srv || !ps)
		return;
	pthread_mutex_lock(&srv->lock);
	int n = ps->count;
	if (n > WCAST_MAX_PL_SNAP) n = WCAST_MAX_PL_SNAP;
	bool unchanged = (n == srv->pl_snap_count);
	for (int i = 0; unchanged && i < n; i++) {
		if (srv->pl_snap[i].track_count != ps->lists[i].track_count ||
		    strcmp(srv->pl_snap[i].name, ps->lists[i].name) != 0) {
			unchanged = false;
		}
	}
	if (unchanged) {
		pthread_mutex_unlock(&srv->lock);
		return;
	}
	free_pl_snap_locked(srv);
	for (int i = 0; i < n; i++) {
		snprintf(srv->pl_snap[i].name, sizeof(srv->pl_snap[i].name), "%s", ps->lists[i].name);
		int tc = ps->lists[i].track_count;
			if (tc > 0 && ps->lists[i].tracks) {
				srv->pl_snap[i].tracks = (char (*)[BROWSER_MAX_PATH])malloc((size_t)tc * BROWSER_MAX_PATH);
				if (srv->pl_snap[i].tracks) {
					for (int t = 0; t < tc; t++) {
						snprintf(srv->pl_snap[i].tracks[t], BROWSER_MAX_PATH, "%s",
						         ps->lists[i].tracks[t].path);
					}
					srv->pl_snap[i].track_count = tc;
				}
			}
	}
	srv->pl_snap_count = n;
	pthread_mutex_unlock(&srv->lock);
}

bool web_cast_start(WebCastServer *srv, uint16_t preferred_port)
{
	if (!srv || srv->running)
		return srv != NULL && srv->running != 0;
	srv->preferred_port = preferred_port ? preferred_port : 8080;
	srv->running = 1;

#ifndef WAVE360_HOST_TEST
	// Run on HW thread 1 (dedicated core slot, 256 KB stack)
	NTSTATUS st = xsdk_thread_create_on(&srv->thread_handle, 256 * 1024, wcast_thread_entry, srv, 1);
	if (!NT_SUCCESS(st)) {
		srv->running = 0;
		return false;
	}
#else
	if (pthread_create(&srv->thread_handle, NULL, wcast_thread_entry, srv) != 0) {
		srv->running = 0;
		return false;
	}
	srv->thread_started = true;
#endif
	return true;
}

void web_cast_stop(WebCastServer *srv)
{
	if (!srv || !srv->running)
		return;
	srv->running = 0;
	ws_mic_stop_and_join(srv);
#ifndef WAVE360_HOST_TEST
	if (srv->thread_handle) {
		NtWaitForSingleObjectEx(srv->thread_handle, 0, 0, NULL);
		NtClose(srv->thread_handle);
		srv->thread_handle = 0;
	}
#else
	if (srv->thread_started) {
		pthread_join(srv->thread_handle, NULL);
		srv->thread_started = false;
	}
#endif
}

bool web_cast_is_running(const WebCastServer *srv)
{
	return srv && srv->running != 0;
}

void web_cast_get_snapshot(WebCastServer *srv, WebCastSnapshot *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!srv)
		return;
	pthread_mutex_lock(&srv->lock);
	out->running = (srv->running != 0);
	out->link_up = srv->link_up;
	out->has_ip = srv->has_ip;
	out->dlna_active = srv->ssdp_ok && srv->has_ip;
	snprintf(out->ip_str, sizeof(out->ip_str), "%s", srv->ip_str);
	out->port = srv->bound_port;
	snprintf(out->url_str, sizeof(out->url_str), "%s", srv->url_str);
	out->active_clients = srv->active_clients;
	out->cast_count = srv->cast_count;
	out->upload_count = srv->upload_count;
	out->dlna_count = srv->dlna_count;
	snprintf(out->last_event, sizeof(out->last_event), "%s", srv->last_event);
	out->lang = srv->ui_lang;
	out->heat_sec = srv->ui_heat_sec;
	out->heat_level = srv->ui_heat_level;
	pthread_mutex_unlock(&srv->lock);
}

bool web_cast_poll_command(WebCastServer *srv, WebCastCommand *out)
{
	if (!srv || !out)
		return false;
	bool got = false;
	pthread_mutex_lock(&srv->lock);
	if (srv->cmd_head != srv->cmd_tail) {
		*out = srv->cmd_q[srv->cmd_head];
		srv->cmd_head = (srv->cmd_head + 1) % WCAST_CMD_QUEUE_CAP;
		got = true;
	}
	pthread_mutex_unlock(&srv->lock);
	return got;
}
