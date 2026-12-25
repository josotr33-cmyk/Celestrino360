#include "audio_engine.h"
#include "fast_io.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef WAVE360_HOST_TEST
#include "xsdk/audio.h"
#include "xsdk/kernel.h"
#include "xsdk/thread.h"
#endif

// Big-endian-safe decoder implementations (no x86/ARM SIMD)
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_SIMD
#define DR_MP3_NO_STDIO
#include "../third_party/dr_mp3.h"

#define DR_WAV_IMPLEMENTATION
#define DR_WAV_NO_STDIO
#include "../third_party/dr_wav.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_SIMD
#define DR_FLAC_NO_STDIO
#include "../third_party/dr_flac.h"

#define STB_VORBIS_NO_PUSHDATA_API
#include "../third_party/stb_vorbis.c"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const EqPreset g_eq_presets[AUDIO_EQ_PRESET_COUNT] = {
	{ "Normal",       0.0f,  0.0f,  0.0f },
	{ "Grave Forte",  5.5f,  0.5f,  1.5f },
	{ "Sub-Grave",    7.5f, -1.0f,  1.0f },
	{ "Pop",          2.5f,  1.5f,  3.5f },
	{ "Rock",         4.5f, -1.0f,  4.0f },
	{ "Funk / Trap",  6.5f, -1.5f,  3.0f },
	{ "Sertanejo",    3.0f,  2.5f,  2.5f },
	{ "Eletrônica",   5.0f, -2.0f,  4.5f },
	{ "Hip-Hop",      6.0f,  0.0f,  2.5f },
	{ "Vocal",       -1.0f,  4.5f,  2.0f },
	{ "Acústico",     2.0f,  1.5f,  3.5f },
	{ "Noturno",     -3.0f,  2.5f, -1.5f },
};

const EqPreset *audio_eq_preset_info(int index)
{
	if (index < 0 || index >= AUDIO_EQ_PRESET_COUNT)
		index = 0;
	return &g_eq_presets[index];
}

// ---------------------------------------------------------------------------
// 3-band stereo biquad equalizer (Low Shelf 110 Hz, Peaking 1.2 kHz, High Shelf 8.5 kHz)
// ---------------------------------------------------------------------------
typedef struct {
	float b0, b1, b2, a1, a2;
	float z1_l, z2_l;
	float z1_r, z2_r;
} Biquad;

typedef struct {
	Biquad low;
	Biquad mid;
	Biquad high;
	int configured_preset;
} EqState;

static void biquad_reset(Biquad *q)
{
	q->z1_l = q->z2_l = 0.0f;
	q->z1_r = q->z2_r = 0.0f;
}

static void biquad_set_low_shelf(Biquad *q, float freq, float fs, float gain_db)
{
	float A = powf(10.0f, gain_db / 40.0f);
	float w0 = 2.0f * (float)M_PI * freq / fs;
	float cw = cosf(w0);
	float sw = sinf(w0);
	float alpha = sw / 2.0f * sqrtf(2.0f);
	float two_sqrtA_alpha = 2.0f * sqrtf(A) * alpha;

	float b0 = A * ((A + 1.0f) - (A - 1.0f) * cw + two_sqrtA_alpha);
	float b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cw);
	float b2 = A * ((A + 1.0f) - (A - 1.0f) * cw - two_sqrtA_alpha);
	float a0 = (A + 1.0f) + (A - 1.0f) * cw + two_sqrtA_alpha;
	float a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cw);
	float a2 = (A + 1.0f) + (A - 1.0f) * cw - two_sqrtA_alpha;

	q->b0 = b0 / a0;
	q->b1 = b1 / a0;
	q->b2 = b2 / a0;
	q->a1 = a1 / a0;
	q->a2 = a2 / a0;
}

static void biquad_set_high_shelf(Biquad *q, float freq, float fs, float gain_db)
{
	float A = powf(10.0f, gain_db / 40.0f);
	float w0 = 2.0f * (float)M_PI * freq / fs;
	float cw = cosf(w0);
	float sw = sinf(w0);
	float alpha = sw / 2.0f * sqrtf(2.0f);
	float two_sqrtA_alpha = 2.0f * sqrtf(A) * alpha;

	float b0 = A * ((A + 1.0f) + (A - 1.0f) * cw + two_sqrtA_alpha);
	float b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cw);
	float b2 = A * ((A + 1.0f) + (A - 1.0f) * cw - two_sqrtA_alpha);
	float a0 = (A + 1.0f) - (A - 1.0f) * cw + two_sqrtA_alpha;
	float a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cw);
	float a2 = (A + 1.0f) - (A - 1.0f) * cw - two_sqrtA_alpha;

	q->b0 = b0 / a0;
	q->b1 = b1 / a0;
	q->b2 = b2 / a0;
	q->a1 = a1 / a0;
	q->a2 = a2 / a0;
}

static void biquad_set_peaking(Biquad *q, float freq, float fs, float Q, float gain_db)
{
	float A = powf(10.0f, gain_db / 40.0f);
	float w0 = 2.0f * (float)M_PI * freq / fs;
	float cw = cosf(w0);
	float sw = sinf(w0);
	float alpha = sw / (2.0f * Q);

	float b0 = 1.0f + alpha * A;
	float b1 = -2.0f * cw;
	float b2 = 1.0f - alpha * A;
	float a0 = 1.0f + alpha / A;
	float a1 = -2.0f * cw;
	float a2 = 1.0f - alpha / A;

	q->b0 = b0 / a0;
	q->b1 = b1 / a0;
	q->b2 = b2 / a0;
	q->a1 = a1 / a0;
	q->a2 = a2 / a0;
}

static inline void biquad_process_stereo(Biquad *q, float *l, float *r)
{
	float xl = *l;
	float yl = q->b0 * xl + q->z1_l;
	q->z1_l = q->b1 * xl - q->a1 * yl + q->z2_l;
	q->z2_l = q->b2 * xl - q->a2 * yl;
	*l = yl;

	float xr = *r;
	float yr = q->b0 * xr + q->z1_r;
	q->z1_r = q->b1 * xr - q->a1 * yr + q->z2_r;
	q->z2_r = q->b2 * xr - q->a2 * yr;
	*r = yr;
}

static void eq_configure(EqState *eq, int preset_idx)
{
	const EqPreset *p = audio_eq_preset_info(preset_idx);
	biquad_set_low_shelf(&eq->low, 110.0f, (float)AUDIO_OUT_RATE, p->low_db);
	biquad_set_peaking(&eq->mid, 1200.0f, (float)AUDIO_OUT_RATE, 0.9f, p->mid_db);
	biquad_set_high_shelf(&eq->high, 8500.0f, (float)AUDIO_OUT_RATE, p->high_db);
	eq->configured_preset = preset_idx;
}

static inline float soft_limit(float x)
{
	if (x > 0.92f)
		return 0.92f + (x - 0.92f) / (1.0f + (x - 0.92f) * 3.5f);
	if (x < -0.92f)
		return -0.92f + (x + 0.92f) / (1.0f - (x + 0.92f) * 3.5f);
	return x;
}

// ---------------------------------------------------------------------------
// 24-band logarithmic Goertzel spectrum analyzer (60 Hz .. 14 kHz, super fast on PPC)
// ---------------------------------------------------------------------------
typedef struct {
	float coeff[AUDIO_SPECTRUM_BANDS];
	float hann[256];
	float bands[AUDIO_SPECTRUM_BANDS];
	float peaks[AUDIO_SPECTRUM_BANDS];
	float bass;
	float mid;
} SpectrumAnalyzer;

static void spectrum_init(SpectrumAnalyzer *sp)
{
	memset(sp, 0, sizeof(*sp));
	// 24 logarithmically spaced musical center frequencies from 60 Hz to 14000 Hz
	const float f_min = 60.0f;
	const float f_max = 14000.0f;
	const float ratio = powf(f_max / f_min, 1.0f / (float)(AUDIO_SPECTRUM_BANDS - 1));
	for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
		float freq = f_min * powf(ratio, (float)b);
		float w = 2.0f * (float)M_PI * freq / (float)AUDIO_OUT_RATE;
		sp->coeff[b] = 2.0f * cosf(w);
	}
	for (int i = 0; i < 256; i++) {
		sp->hann[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / 255.0f));
	}
}

static void spectrum_decay(SpectrumAnalyzer *sp)
{
	for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
		sp->bands[b] *= 0.88f;
		if (sp->bands[b] < 0.002f)
			sp->bands[b] = 0.0f;
		sp->peaks[b] -= 0.012f;
		if (sp->peaks[b] < sp->bands[b])
			sp->peaks[b] = sp->bands[b];
	}
	sp->bass *= 0.88f;
	sp->mid *= 0.88f;
}

static void spectrum_analyze_256(SpectrumAnalyzer *sp, const float *left, const float *right)
{
	float mono[256];
	for (int i = 0; i < 256; i++) {
		mono[i] = 0.5f * (left[i] + right[i]) * sp->hann[i];
	}

	float bass_sum = 0.0f;
	float mid_sum = 0.0f;

	for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
		float c = sp->coeff[b];
		float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f;
		for (int i = 0; i < 256; i++) {
			s0 = mono[i] + c * s1 - s2;
			s2 = s1;
			s1 = s0;
		}
		float power = s1 * s1 + s2 * s2 - c * s1 * s2;
		if (power < 0.0f)
			power = 0.0f;
		float mag = sqrtf(power) / 36.0f;
		// Perceptual tilt so high frequencies remain lively like modern music visualizers
		float tilt = 0.85f + 0.055f * (float)b;
		float db_val = log1pf(mag * tilt * 7.2f) / 2.20f;
		if (db_val > 1.0f)
			db_val = 1.0f;

		// Fast attack, smooth musical release
		float prev = sp->bands[b];
		float smoothed = (db_val > prev) ? (prev * 0.35f + db_val * 0.65f) : (prev * 0.84f + db_val * 0.16f);
		sp->bands[b] = smoothed;

		if (smoothed > sp->peaks[b])
			sp->peaks[b] = smoothed;
		else {
			sp->peaks[b] -= 0.008f;
			if (sp->peaks[b] < smoothed)
				sp->peaks[b] = smoothed;
		}

		if (b < 5)
			bass_sum += smoothed;
		else if (b >= 6 && b < 14)
			mid_sum += smoothed;
	}

	sp->bass = bass_sum / 5.0f;
	sp->mid = mid_sum / 8.0f;
}

// ---------------------------------------------------------------------------
// FastFile callback adapters for dr_mp3 / dr_wav / dr_flac
// ---------------------------------------------------------------------------
static size_t ff_mp3_read(void *ud, void *dst, size_t bytes)
{
	return fast_file_read((FastFile *)ud, dst, bytes);
}
static drmp3_bool32 ff_mp3_seek(void *ud, int offset, drmp3_seek_origin origin)
{
	int w = (origin == DRMP3_SEEK_CUR) ? SEEK_CUR : (origin == DRMP3_SEEK_END) ? SEEK_END : SEEK_SET;
	return fast_file_seek((FastFile *)ud, (int64_t)offset, w) ? DRMP3_TRUE : DRMP3_FALSE;
}
static drmp3_bool32 ff_mp3_tell(void *ud, drmp3_int64 *cursor)
{
	if (!cursor)
		return DRMP3_FALSE;
	*cursor = (drmp3_int64)fast_file_tell((FastFile *)ud);
	return DRMP3_TRUE;
}

static size_t ff_wav_read(void *ud, void *dst, size_t bytes)
{
	return fast_file_read((FastFile *)ud, dst, bytes);
}
static drwav_bool32 ff_wav_seek(void *ud, int offset, drwav_seek_origin origin)
{
	int w = (origin == DRWAV_SEEK_CUR) ? SEEK_CUR : (origin == DRWAV_SEEK_END) ? SEEK_END : SEEK_SET;
	return fast_file_seek((FastFile *)ud, (int64_t)offset, w) ? DRWAV_TRUE : DRWAV_FALSE;
}
static drwav_bool32 ff_wav_tell(void *ud, drwav_int64 *cursor)
{
	if (!cursor)
		return DRWAV_FALSE;
	*cursor = (drwav_int64)fast_file_tell((FastFile *)ud);
	return DRWAV_TRUE;
}

static size_t ff_flac_read(void *ud, void *dst, size_t bytes)
{
	return fast_file_read((FastFile *)ud, dst, bytes);
}
static drflac_bool32 ff_flac_seek(void *ud, int offset, drflac_seek_origin origin)
{
	int w = (origin == DRFLAC_SEEK_CUR) ? SEEK_CUR : (origin == DRFLAC_SEEK_END) ? SEEK_END : SEEK_SET;
	return fast_file_seek((FastFile *)ud, (int64_t)offset, w) ? DRFLAC_TRUE : DRFLAC_FALSE;
}
static drflac_bool32 ff_flac_tell(void *ud, drflac_int64 *cursor)
{
	if (!cursor)
		return DRFLAC_FALSE;
	*cursor = (drflac_int64)fast_file_tell((FastFile *)ud);
	return DRFLAC_TRUE;
}

// ---------------------------------------------------------------------------
// Cancelable HTTP / DLNA / Shoutcast audio stream reader (TCP, chunked, ICY)
// ---------------------------------------------------------------------------
typedef struct {
	int fd;
	volatile int *abort_flag;
	bool chunked;
	bool eof;
	uint64_t content_length; // 0 if unknown / infinite stream
	uint64_t body_read;
	size_t chunk_rem;
	bool chunk_need_crlf;

	uint8_t prebuf[4096];
	size_t pre_pos;
	size_t pre_len;

	char content_type[128];
	char icy_name[META_TEXT_MAX];
} HttpStream;

static void http_stream_close(HttpStream *hs)
{
	if (!hs)
		return;
	if (hs->fd >= 0) {
		close(hs->fd);
		hs->fd = -1;
	}
	hs->eof = true;
}

static bool http_stream_aborted(const HttpStream *hs)
{
	return hs && hs->abort_flag && __atomic_load_n(hs->abort_flag, __ATOMIC_ACQUIRE) != 0;
}

static ssize_t http_raw_recv(HttpStream *hs, void *dst, size_t len, int max_wait_ms)
{
	if (!hs || hs->fd < 0 || len == 0)
		return 0;
	int waited = 0;
	while (waited < max_wait_ms) {
		if (http_stream_aborted(hs))
			return -1;
		struct pollfd pfd;
		pfd.fd = hs->fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		int pr = poll(&pfd, 1, 100);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0) {
			waited += 100;
			continue;
		}
		if (pfd.revents & (POLLERR | POLLNVAL))
			return -1;
		ssize_t r = recv(hs->fd, dst, len, 0);
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
				waited += 50;
				continue;
			}
			return -1;
		}
		return r;
	}
	return -1;
}

static int http_raw_byte(HttpStream *hs)
{
	if (hs->pre_pos < hs->pre_len)
		return (int)hs->prebuf[hs->pre_pos++];
	uint8_t b = 0;
	ssize_t r = http_raw_recv(hs, &b, 1, 6000);
	if (r <= 0) {
		hs->eof = true;
		return -1;
	}
	return (int)b;
}

static size_t http_stream_read(HttpStream *hs, void *dst, size_t want)
{
	if (!hs || !dst || want == 0 || hs->eof)
		return 0;

	uint8_t *out = (uint8_t *)dst;
	size_t got = 0;

	while (got < want && !hs->eof) {
		if (http_stream_aborted(hs)) {
			hs->eof = true;
			break;
		}

		if (!hs->chunked) {
			if (hs->content_length > 0 && hs->body_read >= hs->content_length) {
				hs->eof = true;
				break;
			}
			size_t lim = want - got;
			if (hs->content_length > 0) {
				uint64_t rem = hs->content_length - hs->body_read;
				if (lim > rem)
					lim = (size_t)rem;
			}
			if (hs->pre_pos < hs->pre_len) {
				size_t avail = hs->pre_len - hs->pre_pos;
				size_t take = avail < lim ? avail : lim;
				memcpy(out + got, hs->prebuf + hs->pre_pos, take);
				hs->pre_pos += take;
				hs->body_read += take;
				got += take;
				continue;
			}
			ssize_t r = http_raw_recv(hs, out + got, lim, 8000);
			if (r <= 0) {
				hs->eof = true;
				break;
			}
			hs->body_read += (uint64_t)r;
			got += (size_t)r;
		} else {
			if (hs->chunk_rem == 0) {
				if (hs->chunk_need_crlf) {
					int c1 = http_raw_byte(hs);
					if (c1 == '\r')
						(void)http_raw_byte(hs);
					hs->chunk_need_crlf = false;
				}
				char line[32];
				size_t lp = 0;
				for (;;) {
					int c = http_raw_byte(hs);
					if (c < 0) {
						hs->eof = true;
						return got;
					}
					if (c == '\n')
						break;
					if (c != '\r' && lp + 1 < sizeof(line))
						line[lp++] = (char)c;
				}
				line[lp] = '\0';
				char *semi = strchr(line, ';');
				if (semi)
					*semi = '\0';
				unsigned long csz = strtoul(line, NULL, 16);
				if (csz == 0) {
					hs->eof = true;
					break;
				}
				hs->chunk_rem = (size_t)csz;
				hs->chunk_need_crlf = true;
			}
			size_t lim = want - got;
			if (lim > hs->chunk_rem)
				lim = hs->chunk_rem;
			if (hs->pre_pos < hs->pre_len) {
				size_t avail = hs->pre_len - hs->pre_pos;
				size_t take = avail < lim ? avail : lim;
				memcpy(out + got, hs->prebuf + hs->pre_pos, take);
				hs->pre_pos += take;
				hs->chunk_rem -= take;
				hs->body_read += take;
				got += take;
				continue;
			}
			ssize_t r = http_raw_recv(hs, out + got, lim, 8000);
			if (r <= 0) {
				hs->eof = true;
				break;
			}
			hs->chunk_rem -= (size_t)r;
			hs->body_read += (uint64_t)r;
			got += (size_t)r;
		}
	}

	return got;
}

static bool http_parse_url(const char *url, char *host, size_t host_cap, uint16_t *out_port, char *path, size_t path_cap)
{
	if (!url)
		return false;
	const char *p = url;
	if (strncasecmp(p, "http://", 7) == 0) {
		p += 7;
	} else {
		return false;
	}
	const char *slash = strchr(p, '/');
	const char *host_end = slash ? slash : (p + strlen(p));
	const char *colon = NULL;
	for (const char *q = p; q < host_end; q++) {
		if (*q == ':')
			colon = q;
	}
	size_t hlen = (size_t)((colon ? colon : host_end) - p);
	if (hlen == 0 || hlen >= host_cap)
		return false;
	memcpy(host, p, hlen);
	host[hlen] = '\0';
	uint16_t port = 80;
	if (colon && colon + 1 < host_end) {
		long v = strtol(colon + 1, NULL, 10);
		if (v > 0 && v <= 65535)
			port = (uint16_t)v;
	}
	*out_port = port;
	if (slash)
		snprintf(path, path_cap, "%s", slash);
	else
		snprintf(path, path_cap, "/");
	return true;
}

static int http_connect_host(const char *host, uint16_t port, volatile int *abort_flag)
{
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);

	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
		struct addrinfo hints, *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
			return -1;
		sa.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
		freeaddrinfo(res);
	}

	if (abort_flag && __atomic_load_n(abort_flag, __ATOMIC_ACQUIRE) != 0)
		return -1;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;

	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);

	int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
	if (rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
		close(fd);
		return -1;
	}
	if (rc < 0) {
		int waited = 0;
		bool connected = false;
		while (waited < 5000) {
			if (abort_flag && __atomic_load_n(abort_flag, __ATOMIC_ACQUIRE) != 0) {
				close(fd);
				return -1;
			}
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, 100);
			if (pr > 0) {
				if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
					close(fd);
					return -1;
				}
				connected = true;
				break;
			}
			if (pr < 0 && errno != EINTR) {
				close(fd);
				return -1;
			}
			waited += 100;
		}
		if (!connected) {
			close(fd);
			return -1;
		}
	}
	if (flags >= 0)
		fcntl(fd, F_SETFL, flags);
	return fd;
}

static bool http_stream_open(HttpStream *hs, const char *url, volatile int *abort_flag, char *err_buf, size_t err_cap)
{
	memset(hs, 0, sizeof(*hs));
	hs->fd = -1;
	hs->abort_flag = abort_flag;

	char cur_url[BROWSER_MAX_PATH];
	snprintf(cur_url, sizeof(cur_url), "%s", url ? url : "");

	for (int redir = 0; redir < 5; redir++) {
		char host[128];
		char path[BROWSER_MAX_PATH];
		uint16_t port = 80;
		if (!http_parse_url(cur_url, host, sizeof(host), &port, path, sizeof(path))) {
			snprintf(err_buf, err_cap, "URL inválida (use http://...)");
			return false;
		}

		int fd = http_connect_host(host, port, abort_flag);
		if (fd < 0) {
			snprintf(err_buf, err_cap, "Não conectou ao stream HTTP");
			return false;
		}
		hs->fd = fd;

		char req[1024];
		int rlen = snprintf(req, sizeof(req),
			"GET %s HTTP/1.1\r\n"
			"Host: %s:%u\r\n"
			"User-Agent: Celestrino360/1.5 DLNA\r\n"
			"Accept: */*\r\n"
			"Icy-MetaData: 0\r\n"
			"Connection: close\r\n\r\n",
			path, host, (unsigned)port);
		size_t sent = 0;
		while (sent < (size_t)rlen) {
			ssize_t w = send(fd, req + sent, (size_t)rlen - sent, 0);
			if (w <= 0) {
				http_stream_close(hs);
				snprintf(err_buf, err_cap, "Falha ao enviar pedido HTTP");
				return false;
			}
			sent += (size_t)w;
		}

		char hdr[4096];
		size_t hlen = 0;
		char *hend = NULL;
		while (hlen + 1 < sizeof(hdr)) {
			ssize_t r = http_raw_recv(hs, hdr + hlen, sizeof(hdr) - 1 - hlen, 5000);
			if (r <= 0)
				break;
			hlen += (size_t)r;
			hdr[hlen] = '\0';
			hend = strstr(hdr, "\r\n\r\n");
			if (hend)
				break;
		}
		if (!hend) {
			http_stream_close(hs);
			snprintf(err_buf, err_cap, "Resposta HTTP inválida do stream");
			return false;
		}

		int status_code = 0;
		if (strncmp(hdr, "ICY ", 4) == 0) {
			status_code = atoi(hdr + 4);
		} else {
			const char *sp = strchr(hdr, ' ');
			if (sp)
				status_code = atoi(sp + 1);
		}

		char location[BROWSER_MAX_PATH] = { 0 };
		hs->chunked = false;
		hs->content_length = 0;
		hs->content_type[0] = '\0';
		hs->icy_name[0] = '\0';

		char *line = strstr(hdr, "\r\n");
		while (line && line < hend) {
			line += 2;
			char *next = strstr(line, "\r\n");
			if (!next || next > hend)
				break;
			*next = '\0';
			if (strncasecmp(line, "Content-Type:", 13) == 0) {
				const char *v = line + 13;
				while (*v == ' ' || *v == '\t') v++;
				snprintf(hs->content_type, sizeof(hs->content_type), "%s", v);
			} else if (strncasecmp(line, "Content-Length:", 15) == 0) {
				const char *v = line + 15;
				while (*v == ' ' || *v == '\t') v++;
				hs->content_length = (uint64_t)strtoull(v, NULL, 10);
			} else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
				if (strstr(line + 18, "chunked") || strstr(line + 18, "Chunked"))
					hs->chunked = true;
			} else if (strncasecmp(line, "Location:", 9) == 0) {
				const char *v = line + 9;
				while (*v == ' ' || *v == '\t') v++;
				snprintf(location, sizeof(location), "%s", v);
			} else if (strncasecmp(line, "icy-name:", 9) == 0) {
				const char *v = line + 9;
				while (*v == ' ' || *v == '\t') v++;
				snprintf(hs->icy_name, sizeof(hs->icy_name), "%s", v);
			}
			line = next;
		}

		if ((status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 || status_code == 308) &&
		    location[0]) {
			http_stream_close(hs);
			if (strncmp(location, "http://", 7) == 0) {
				snprintf(cur_url, sizeof(cur_url), "%s", location);
			} else if (location[0] == '/') {
				snprintf(cur_url, sizeof(cur_url), "http://%s:%u%s", host, (unsigned)port, location);
			} else {
				snprintf(err_buf, err_cap, "Redirecionamento HTTPS não suportado");
				return false;
			}
			continue;
		}

		if (status_code < 200 || status_code >= 300) {
			http_stream_close(hs);
			snprintf(err_buf, err_cap, "Stream retornou HTTP %d", status_code);
			return false;
		}

		size_t body_off = (size_t)((hend + 4) - hdr);
		size_t extra = hlen - body_off;
		if (extra > sizeof(hs->prebuf))
			extra = sizeof(hs->prebuf);
		if (extra > 0) {
			memcpy(hs->prebuf, hend + 4, extra);
			hs->pre_pos = 0;
			hs->pre_len = extra;
		}
		hs->eof = false;
		hs->body_read = 0;
		hs->chunk_rem = 0;
		hs->chunk_need_crlf = false;
		return true;
	}

	snprintf(err_buf, err_cap, "Muitos redirecionamentos HTTP");
	return false;
}

typedef struct {
	HttpStream hs;
	uint8_t sniff[512];
	size_t sniff_pos;
	size_t sniff_len;
} BufferedHttpStream;

static size_t bhs_read(BufferedHttpStream *bhs, void *dst, size_t bytes)
{
	uint8_t *out = (uint8_t *)dst;
	size_t got = 0;
	if (bhs->sniff_pos < bhs->sniff_len) {
		size_t avail = bhs->sniff_len - bhs->sniff_pos;
		size_t take = avail < bytes ? avail : bytes;
		memcpy(out, bhs->sniff + bhs->sniff_pos, take);
		bhs->sniff_pos += take;
		got += take;
	}
	if (got < bytes)
		got += http_stream_read(&bhs->hs, out + got, bytes - got);
	return got;
}

static size_t http_mp3_read(void *ud, void *dst, size_t bytes)
{
	return bhs_read((BufferedHttpStream *)ud, dst, bytes);
}
static drmp3_bool32 http_mp3_seek(void *ud, int offset, drmp3_seek_origin origin)
{
	(void)ud;
	(void)offset;
	(void)origin;
	return DRMP3_FALSE;
}
static size_t http_flac_read(void *ud, void *dst, size_t bytes)
{
	return bhs_read((BufferedHttpStream *)ud, dst, bytes);
}
static drflac_bool32 http_flac_seek(void *ud, int offset, drflac_seek_origin origin)
{
	(void)ud;
	(void)offset;
	(void)origin;
	return DRFLAC_FALSE;
}

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---------------------------------------------------------------------------
// Unified streaming codec wrapper + linear 48 kHz resampler
// ---------------------------------------------------------------------------
enum {
	DECODE_CHUNK_FRAMES = 2048,
	OGG_STDIO_BUF_SIZE = 256 * 1024,
};

typedef enum {
	DEC_SRC_FILE = 0,
	DEC_SRC_MEMORY = 1,
	DEC_SRC_HTTP = 2,
} DecoderSource;

typedef struct {
	AudioFormat format;
	DecoderSource source;
	FastFile ff;
	uint8_t *mem_buf;
	size_t mem_len;
	BufferedHttpStream *bhs;
	bool raw_pcm_big_endian;
	bool raw_pcm_float;
	uint16_t raw_pcm_bits;
	uint64_t raw_pcm_bytes_rem; // 0 = infinite live stream
	uint8_t raw_pcm_byte_buf[DECODE_CHUNK_FRAMES * 8];

	drmp3 mp3;
	drwav wav;
	drflac *flac;
	stb_vorbis *ogg;
	FILE *ogg_fp;
	char *ogg_buf;
	bool opened;

	uint32_t sample_rate;
	uint32_t channels;
	uint64_t total_src_frames;
	uint64_t decoded_src_frames;
	bool eof;

	// Resampler state (source rate -> 48000 Hz)
	double resample_step; // src_rate / 48000.0
	double resample_pos;  // fractional position inside src_stereo
	float src_stereo[DECODE_CHUNK_FRAMES * 2];
	size_t src_count;
	float prev_l, prev_r;
	bool has_prev;
	float raw_tmp[DECODE_CHUNK_FRAMES * 2];
} ActiveDecoder;

static void decoder_close(ActiveDecoder *dec)
{
	if (!dec->opened)
		return;
	switch (dec->format) {
	case AUDIO_FMT_MP3:
		drmp3_uninit(&dec->mp3);
		if (dec->source == DEC_SRC_FILE)
			fast_file_close(&dec->ff);
		break;
	case AUDIO_FMT_WAV:
		drwav_uninit(&dec->wav);
		if (dec->source == DEC_SRC_FILE)
			fast_file_close(&dec->ff);
		break;
	case AUDIO_FMT_FLAC:
		if (dec->flac) {
			drflac_close(dec->flac);
			dec->flac = NULL;
		}
		if (dec->source == DEC_SRC_FILE)
			fast_file_close(&dec->ff);
		break;
	case AUDIO_FMT_OGG:
		if (dec->ogg) {
			stb_vorbis_close(dec->ogg);
			dec->ogg = NULL;
		}
		if (dec->ogg_fp) {
			fclose(dec->ogg_fp);
			dec->ogg_fp = NULL;
		}
		free(dec->ogg_buf);
		dec->ogg_buf = NULL;
		break;
	case AUDIO_FMT_PCM:
		break;
	default:
		break;
	}
	if (dec->bhs) {
		http_stream_close(&dec->bhs->hs);
		free(dec->bhs);
		dec->bhs = NULL;
	}
	if (dec->mem_buf) {
		free(dec->mem_buf);
		dec->mem_buf = NULL;
		dec->mem_len = 0;
	}
	dec->opened = false;
	dec->format = AUDIO_FMT_NONE;
	dec->source = DEC_SRC_FILE;
	dec->eof = true;
}

static bool decoder_open(ActiveDecoder *dec, const char *path, TrackMetadata *meta, char *err_buf, size_t err_cap)
{
	decoder_close(dec);
	memset(dec, 0, sizeof(*dec));
	dec->ff.fd = -1;

	AudioFormat fmt = browser_detect_format(path);
	if (fmt == AUDIO_FMT_NONE) {
		snprintf(err_buf, err_cap, "Formato de áudio não suportado");
		return false;
	}

	// Load tags + embedded/folder cover art off the UI thread
	metadata_load(meta, path);

	dec->source = DEC_SRC_FILE;
	dec->format = fmt;
	if (fmt == AUDIO_FMT_MP3) {
		if (!fast_file_open(&dec->ff, path)) {
			snprintf(err_buf, err_cap, "Erro ao abrir arquivo MP3");
			return false;
		}
		if (!drmp3_init(&dec->mp3, ff_mp3_read, ff_mp3_seek, ff_mp3_tell, NULL, &dec->ff, NULL)) {
			fast_file_close(&dec->ff);
			snprintf(err_buf, err_cap, "Arquivo MP3 inválido ou corrompido");
			return false;
		}
		dec->sample_rate = dec->mp3.sampleRate;
		dec->channels = dec->mp3.channels;
		if (dec->mp3.totalPCMFrameCount != DRMP3_UINT64_MAX && dec->mp3.totalPCMFrameCount > 0) {
			dec->total_src_frames = dec->mp3.totalPCMFrameCount;
		} else {
			// Instant duration estimate without scanning the entire USB file
			uint64_t audio_bytes = (dec->ff.file_size > dec->mp3.streamStartOffset)
			                           ? (dec->ff.file_size - dec->mp3.streamStartOffset)
			                           : dec->ff.file_size;
			uint32_t kbps = 192; // sensible default until first frame refines it
			double est_sec = (double)audio_bytes * 8.0 / ((double)kbps * 1000.0);
			dec->total_src_frames = (uint64_t)(est_sec * (double)dec->sample_rate);
		}
	} else if (fmt == AUDIO_FMT_WAV) {
		if (!fast_file_open(&dec->ff, path)) {
			snprintf(err_buf, err_cap, "Erro ao abrir arquivo WAV");
			return false;
		}
		if (!drwav_init(&dec->wav, ff_wav_read, ff_wav_seek, ff_wav_tell, &dec->ff, NULL)) {
			fast_file_close(&dec->ff);
			snprintf(err_buf, err_cap, "Arquivo WAV inválido");
			return false;
		}
		dec->sample_rate = dec->wav.sampleRate;
		dec->channels = dec->wav.channels;
		dec->total_src_frames = dec->wav.totalPCMFrameCount;
	} else if (fmt == AUDIO_FMT_FLAC) {
		if (!fast_file_open(&dec->ff, path)) {
			snprintf(err_buf, err_cap, "Erro ao abrir arquivo FLAC");
			return false;
		}
		dec->flac = drflac_open(ff_flac_read, ff_flac_seek, ff_flac_tell, &dec->ff, NULL);
		if (!dec->flac) {
			fast_file_close(&dec->ff);
			snprintf(err_buf, err_cap, "Arquivo FLAC inválido");
			return false;
		}
		dec->sample_rate = dec->flac->sampleRate;
		dec->channels = dec->flac->channels;
		dec->total_src_frames = dec->flac->totalPCMFrameCount;
	} else if (fmt == AUDIO_FMT_OGG) {
		dec->ogg_fp = fopen(path, "rb");
		if (!dec->ogg_fp) {
			snprintf(err_buf, err_cap, "Erro ao abrir arquivo OGG");
			return false;
		}
		dec->ogg_buf = (char *)malloc(OGG_STDIO_BUF_SIZE);
		if (dec->ogg_buf)
			setvbuf(dec->ogg_fp, dec->ogg_buf, _IOFBF, OGG_STDIO_BUF_SIZE);

		int vorb_err = 0;
		dec->ogg = stb_vorbis_open_file(dec->ogg_fp, 0, &vorb_err, NULL);
		if (!dec->ogg) {
			fclose(dec->ogg_fp);
			dec->ogg_fp = NULL;
			free(dec->ogg_buf);
			dec->ogg_buf = NULL;
			snprintf(err_buf, err_cap, "Arquivo OGG inválido");
			return false;
		}
		stb_vorbis_info info = stb_vorbis_get_info(dec->ogg);
		dec->sample_rate = (uint32_t)info.sample_rate;
		dec->channels = (uint32_t)info.channels;
		unsigned int total_samples = stb_vorbis_stream_length_in_samples(dec->ogg);
		dec->total_src_frames = (uint64_t)total_samples;

		stb_vorbis_comment cmt = stb_vorbis_get_comment(dec->ogg);
		if (cmt.comment_list && cmt.comment_list_length > 0)
			metadata_apply_vorbis_comments(meta, cmt.comment_list, cmt.comment_list_length);
	}

	if (dec->sample_rate == 0 || dec->channels == 0) {
		decoder_close(dec);
		snprintf(err_buf, err_cap, "Taxa de amostragem inválida");
		return false;
	}

	dec->opened = true;
	dec->eof = false;
	dec->decoded_src_frames = 0;
	dec->resample_step = (double)dec->sample_rate / (double)AUDIO_OUT_RATE;
	dec->resample_pos = 0.0;
	dec->src_count = 0;
	dec->has_prev = false;
	dec->prev_l = dec->prev_r = 0.0f;
	return true;
}

static AudioFormat detect_format_from_bytes(const uint8_t *buf, size_t len, AudioFormat hint)
{
	if (buf && len >= 4) {
		if (memcmp(buf, "fLaC", 4) == 0)
			return AUDIO_FMT_FLAC;
		if (memcmp(buf, "RIFF", 4) == 0 && len >= 12 && memcmp(buf + 8, "WAVE", 4) == 0)
			return AUDIO_FMT_WAV;
		if (memcmp(buf, "OggS", 4) == 0)
			return AUDIO_FMT_OGG;
		if (memcmp(buf, "ID3", 3) == 0)
			return AUDIO_FMT_MP3;
	}
	if (hint != AUDIO_FMT_NONE)
		return hint;
	return AUDIO_FMT_MP3;
}

static bool decoder_open_memory(
	ActiveDecoder *dec, uint8_t *owned_buf, size_t len, AudioFormat fmt_hint,
	const char *display_name, const char *artist_opt,
	TrackMetadata *meta, char *err_buf, size_t err_cap)
{
	decoder_close(dec);
	memset(dec, 0, sizeof(*dec));
	dec->ff.fd = -1;

	if (!owned_buf || len < 16) {
		free(owned_buf);
		snprintf(err_buf, err_cap, "Áudio recebido está vazio");
		return false;
	}

	AudioFormat fmt = detect_format_from_bytes(owned_buf, len, fmt_hint);
	metadata_load_memory(meta, owned_buf, len, display_name);
	if (artist_opt && artist_opt[0] &&
	    (meta->artist[0] == '\0' || strcmp(meta->artist, "Transmitido do Celular (Wi-Fi)") == 0)) {
		snprintf(meta->artist, sizeof(meta->artist), "%s", artist_opt);
	}

	dec->source = DEC_SRC_MEMORY;
	dec->mem_buf = owned_buf;
	dec->mem_len = len;
	dec->format = fmt;

	if (fmt == AUDIO_FMT_MP3) {
		if (!drmp3_init_memory(&dec->mp3, owned_buf, len, NULL)) {
			free(dec->mem_buf);
			dec->mem_buf = NULL;
			snprintf(err_buf, err_cap, "MP3 do celular inválido");
			return false;
		}
		dec->sample_rate = dec->mp3.sampleRate;
		dec->channels = dec->mp3.channels;
		if (dec->mp3.totalPCMFrameCount != DRMP3_UINT64_MAX && dec->mp3.totalPCMFrameCount > 0) {
			dec->total_src_frames = dec->mp3.totalPCMFrameCount;
		} else {
			uint64_t audio_bytes = (len > dec->mp3.streamStartOffset) ? (len - dec->mp3.streamStartOffset) : len;
			double est_sec = (double)audio_bytes * 8.0 / 192000.0;
			dec->total_src_frames = (uint64_t)(est_sec * (double)dec->sample_rate);
		}
	} else if (fmt == AUDIO_FMT_WAV) {
		if (!drwav_init_memory(&dec->wav, owned_buf, len, NULL)) {
			free(dec->mem_buf);
			dec->mem_buf = NULL;
			snprintf(err_buf, err_cap, "WAV do celular inválido");
			return false;
		}
		dec->sample_rate = dec->wav.sampleRate;
		dec->channels = dec->wav.channels;
		dec->total_src_frames = dec->wav.totalPCMFrameCount;
	} else if (fmt == AUDIO_FMT_FLAC) {
		dec->flac = drflac_open_memory(owned_buf, len, NULL);
		if (!dec->flac) {
			free(dec->mem_buf);
			dec->mem_buf = NULL;
			snprintf(err_buf, err_cap, "FLAC do celular inválido");
			return false;
		}
		dec->sample_rate = dec->flac->sampleRate;
		dec->channels = dec->flac->channels;
		dec->total_src_frames = dec->flac->totalPCMFrameCount;
	} else if (fmt == AUDIO_FMT_OGG) {
		int verr = 0;
		dec->ogg = stb_vorbis_open_memory(owned_buf, (int)len, &verr, NULL);
		if (!dec->ogg) {
			free(dec->mem_buf);
			dec->mem_buf = NULL;
			snprintf(err_buf, err_cap, "OGG do celular inválido");
			return false;
		}
		stb_vorbis_info info = stb_vorbis_get_info(dec->ogg);
		dec->sample_rate = (uint32_t)info.sample_rate;
		dec->channels = (uint32_t)info.channels;
		dec->total_src_frames = (uint64_t)stb_vorbis_stream_length_in_samples(dec->ogg);
		stb_vorbis_comment cmt = stb_vorbis_get_comment(dec->ogg);
		if (cmt.comment_list && cmt.comment_list_length > 0)
			metadata_apply_vorbis_comments(meta, cmt.comment_list, cmt.comment_list_length);
	} else {
		free(dec->mem_buf);
		dec->mem_buf = NULL;
		snprintf(err_buf, err_cap, "Formato não suportado");
		return false;
	}

	if (dec->sample_rate == 0 || dec->channels == 0) {
		dec->opened = true;
		decoder_close(dec);
		snprintf(err_buf, err_cap, "Taxa de amostragem inválida");
		return false;
	}

	dec->opened = true;
	dec->eof = false;
	dec->decoded_src_frames = 0;
	dec->resample_step = (double)dec->sample_rate / (double)AUDIO_OUT_RATE;
	dec->resample_pos = 0.0;
	dec->src_count = 0;
	dec->has_prev = false;
	dec->prev_l = dec->prev_r = 0.0f;
	return true;
}

static bool str_contains_ci(const char *hay, const char *needle)
{
	if (!hay || !needle || !needle[0])
		return false;
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return true;
	}
	return false;
}

static int parse_ct_param_int(const char *ct, const char *key, int def_val)
{
	if (!ct || !key)
		return def_val;
	size_t klen = strlen(key);
	for (const char *p = ct; *p; p++) {
		size_t i = 0;
		while (i < klen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)key[i]))
			i++;
		if (i == klen && p[i] == '=') {
			int v = atoi(p + i + 1);
			return v > 0 ? v : def_val;
		}
	}
	return def_val;
}

static bool decoder_open_http(
	ActiveDecoder *dec, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt,
	volatile int *abort_flag, TrackMetadata *meta, char *err_buf, size_t err_cap)
{
	decoder_close(dec);
	memset(dec, 0, sizeof(*dec));
	dec->ff.fd = -1;

	BufferedHttpStream *bhs = (BufferedHttpStream *)calloc(1, sizeof(BufferedHttpStream));
	if (!bhs) {
		snprintf(err_buf, err_cap, "Sem memória para stream HTTP");
		return false;
	}
	if (!http_stream_open(&bhs->hs, url, abort_flag, err_buf, err_cap)) {
		free(bhs);
		return false;
	}

	metadata_free(meta);
	metadata_init_default(meta, (title_opt && title_opt[0]) ? title_opt :
	                            (bhs->hs.icy_name[0] ? bhs->hs.icy_name : "Stream Wi-Fi / DLNA"));
	snprintf(meta->artist, sizeof(meta->artist), "%s",
		(artist_opt && artist_opt[0]) ? artist_opt : "Áudio ao Vivo (Celular / Rede)");
	snprintf(meta->album, sizeof(meta->album), "%s",
		(album_opt && album_opt[0]) ? album_opt : "Celestrino Cast DLNA");
	meta->accent_r = 0.22f;
	meta->accent_g = 0.74f;
	meta->accent_b = 0.98f;

	const char *ct = bhs->hs.content_type;
	bool is_l16 = str_contains_ci(ct, "audio/l16") || str_contains_ci(ct, "audio/pcm");

	if (is_l16) {
		dec->source = DEC_SRC_HTTP;
		dec->bhs = bhs;
		dec->format = AUDIO_FMT_PCM;
		dec->sample_rate = (uint32_t)parse_ct_param_int(ct, "rate", 44100);
		dec->channels = (uint32_t)parse_ct_param_int(ct, "channels", 2);
		dec->raw_pcm_bits = 16;
		dec->raw_pcm_big_endian = true; // RFC 2586 / DLNA audio/L16 is big-endian
		dec->raw_pcm_float = false;
		dec->raw_pcm_bytes_rem = bhs->hs.content_length;
		dec->total_src_frames = (bhs->hs.content_length > 0 && dec->channels > 0)
		                            ? (bhs->hs.content_length / (2u * dec->channels))
		                            : 0;
	} else {
		bhs->sniff_len = http_stream_read(&bhs->hs, bhs->sniff, 64);
		bhs->sniff_pos = 0;
		if (bhs->sniff_len < 4) {
			http_stream_close(&bhs->hs);
			free(bhs);
			snprintf(err_buf, err_cap, "Stream HTTP sem dados de áudio");
			return false;
		}

		AudioFormat fmt = AUDIO_FMT_NONE;
		if (bhs->sniff_len >= 12 && memcmp(bhs->sniff, "RIFF", 4) == 0 && memcmp(bhs->sniff + 8, "WAVE", 4) == 0)
			fmt = AUDIO_FMT_WAV;
		else if (memcmp(bhs->sniff, "fLaC", 4) == 0)
			fmt = AUDIO_FMT_FLAC;
		else if (memcmp(bhs->sniff, "OggS", 4) == 0)
			fmt = AUDIO_FMT_OGG;
		else if (str_contains_ci(ct, "wav") || str_contains_ci(ct, "wave"))
			fmt = AUDIO_FMT_WAV;
		else if (str_contains_ci(ct, "flac"))
			fmt = AUDIO_FMT_FLAC;
		else if (str_contains_ci(ct, "ogg"))
			fmt = AUDIO_FMT_OGG;
		else
			fmt = AUDIO_FMT_MP3;

		if (fmt == AUDIO_FMT_WAV) {
			uint8_t riff[12];
			if (bhs_read(bhs, riff, 12) != 12 || memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
				http_stream_close(&bhs->hs);
				free(bhs);
				snprintf(err_buf, err_cap, "Cabeçalho WAV do stream inválido");
				return false;
			}
			uint16_t audio_fmt = 0, ch = 0, bits = 0;
			uint32_t rate = 0;
			uint32_t data_sz = 0;
			bool found_fmt = false, found_data = false;
			for (int chunks = 0; chunks < 32 && !found_data; chunks++) {
				uint8_t chdr[8];
				if (bhs_read(bhs, chdr, 8) != 8)
					break;
				uint32_t csz = rd_le32(chdr + 4);
				if (memcmp(chdr, "fmt ", 4) == 0 && csz >= 16 && csz <= 256) {
					uint8_t fb[256];
					if (bhs_read(bhs, fb, csz) != csz)
						break;
					audio_fmt = rd_le16(fb);
					ch = rd_le16(fb + 2);
					rate = rd_le32(fb + 4);
					bits = rd_le16(fb + 14);
					found_fmt = true;
					if (csz & 1) {
						uint8_t pad;
						(void)bhs_read(bhs, &pad, 1);
					}
				} else if (memcmp(chdr, "data", 4) == 0) {
					data_sz = csz;
					found_data = true;
				} else {
					uint32_t skip = csz + (csz & 1u);
					uint8_t trash[256];
					while (skip > 0) {
						size_t step = skip > sizeof(trash) ? sizeof(trash) : skip;
						size_t got = bhs_read(bhs, trash, step);
						if (got == 0)
							break;
						skip -= (uint32_t)got;
					}
				}
			}
			if (!found_fmt || !found_data || (audio_fmt != 1 && audio_fmt != 3 && audio_fmt != 0xFFFE) ||
			    ch == 0 || rate == 0 || (bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
				http_stream_close(&bhs->hs);
				free(bhs);
				snprintf(err_buf, err_cap, "Formato WAV do stream não suportado");
				return false;
			}
			dec->source = DEC_SRC_HTTP;
			dec->bhs = bhs;
			dec->format = AUDIO_FMT_PCM;
			dec->sample_rate = rate;
			dec->channels = ch;
			dec->raw_pcm_bits = bits;
			dec->raw_pcm_big_endian = false;
			dec->raw_pcm_float = (audio_fmt == 3);
			bool infinite_wav = (data_sz == 0 || data_sz >= 0x70000000u || bhs->hs.content_length == 0);
			dec->raw_pcm_bytes_rem = infinite_wav ? 0 : (uint64_t)data_sz;
			uint32_t bpf = (uint32_t)ch * (uint32_t)(bits / 8);
			dec->total_src_frames = (!infinite_wav && bpf > 0) ? ((uint64_t)data_sz / bpf) : 0;
		} else if (fmt == AUDIO_FMT_FLAC) {
			dec->source = DEC_SRC_HTTP;
			dec->bhs = bhs;
			dec->format = AUDIO_FMT_FLAC;
			dec->flac = drflac_open(http_flac_read, http_flac_seek, NULL, bhs, NULL);
			if (!dec->flac) {
				http_stream_close(&bhs->hs);
				free(bhs);
				dec->bhs = NULL;
				snprintf(err_buf, err_cap, "Stream FLAC inválido");
				return false;
			}
			dec->sample_rate = dec->flac->sampleRate;
			dec->channels = dec->flac->channels;
			dec->total_src_frames = dec->flac->totalPCMFrameCount;
		} else if (fmt == AUDIO_FMT_OGG) {
			const size_t max_ogg = 24 * 1024 * 1024;
			size_t cap = (bhs->hs.content_length > 0 && bhs->hs.content_length <= max_ogg)
			                 ? (size_t)bhs->hs.content_length
			                 : (2 * 1024 * 1024);
			uint8_t *buf = (uint8_t *)malloc(cap);
			if (!buf) {
				http_stream_close(&bhs->hs);
				free(bhs);
				snprintf(err_buf, err_cap, "Sem memória para OGG");
				return false;
			}
			size_t total = 0;
			while (total < max_ogg) {
				if (total + 16384 > cap) {
					size_t ncap = cap * 2;
					if (ncap > max_ogg) ncap = max_ogg;
					uint8_t *nb = (uint8_t *)realloc(buf, ncap);
					if (!nb) break;
					buf = nb;
					cap = ncap;
				}
				size_t r = bhs_read(bhs, buf + total, cap - total);
				if (r == 0)
					break;
				total += r;
			}
			http_stream_close(&bhs->hs);
			free(bhs);
			return decoder_open_memory(dec, buf, total, AUDIO_FMT_OGG, title_opt, artist_opt, meta, err_buf, err_cap);
		} else {
			dec->source = DEC_SRC_HTTP;
			dec->bhs = bhs;
			dec->format = AUDIO_FMT_MP3;
			if (!drmp3_init(&dec->mp3, http_mp3_read, http_mp3_seek, NULL, NULL, bhs, NULL)) {
				http_stream_close(&bhs->hs);
				free(bhs);
				dec->bhs = NULL;
				snprintf(err_buf, err_cap, "Stream MP3 inválido ou desconectado");
				return false;
			}
			dec->sample_rate = dec->mp3.sampleRate;
			dec->channels = dec->mp3.channels;
			if (bhs->hs.content_length > 0 && bhs->hs.content_length < 0x70000000ULL) {
				double est_sec = (double)bhs->hs.content_length * 8.0 / 192000.0;
				dec->total_src_frames = (uint64_t)(est_sec * (double)dec->sample_rate);
			} else {
				dec->total_src_frames = 0;
			}
		}
	}

	if (dec->sample_rate == 0 || dec->channels == 0) {
		dec->opened = true;
		decoder_close(dec);
		snprintf(err_buf, err_cap, "Taxa de áudio do stream inválida");
		return false;
	}

	dec->opened = true;
	dec->eof = false;
	dec->decoded_src_frames = 0;
	dec->resample_step = (double)dec->sample_rate / (double)AUDIO_OUT_RATE;
	dec->resample_pos = 0.0;
	dec->src_count = 0;
	dec->has_prev = false;
	dec->prev_l = dec->prev_r = 0.0f;
	return true;
}

static size_t decoder_read_src_stereo(ActiveDecoder *dec, float *dst_stereo, size_t max_frames)
{
	if (!dec->opened || dec->eof || max_frames == 0)
		return 0;

	size_t got = 0;
	uint32_t ch = dec->channels;

	if (dec->format == AUDIO_FMT_MP3) {
		if (ch == 2) {
			got = (size_t)drmp3_read_pcm_frames_f32(&dec->mp3, max_frames, dst_stereo);
		} else if (ch == 1) {
			got = (size_t)drmp3_read_pcm_frames_f32(&dec->mp3, max_frames, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i];
			}
		} else {
			size_t lim = max_frames;
			if (lim * ch > DECODE_CHUNK_FRAMES * 2)
				lim = (DECODE_CHUNK_FRAMES * 2) / ch;
			got = (size_t)drmp3_read_pcm_frames_f32(&dec->mp3, lim, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i * ch];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i * ch + 1];
			}
		}
	} else if (dec->format == AUDIO_FMT_WAV) {
		if (ch == 2) {
			got = (size_t)drwav_read_pcm_frames_f32(&dec->wav, max_frames, dst_stereo);
		} else if (ch == 1) {
			got = (size_t)drwav_read_pcm_frames_f32(&dec->wav, max_frames, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i];
			}
		} else {
			size_t lim = max_frames;
			if (lim * ch > DECODE_CHUNK_FRAMES * 2)
				lim = (DECODE_CHUNK_FRAMES * 2) / ch;
			got = (size_t)drwav_read_pcm_frames_f32(&dec->wav, lim, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i * ch];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i * ch + 1];
			}
		}
	} else if (dec->format == AUDIO_FMT_FLAC) {
		if (ch == 2) {
			got = (size_t)drflac_read_pcm_frames_f32(dec->flac, max_frames, dst_stereo);
		} else if (ch == 1) {
			got = (size_t)drflac_read_pcm_frames_f32(dec->flac, max_frames, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i];
			}
		} else {
			size_t lim = max_frames;
			if (lim * ch > DECODE_CHUNK_FRAMES * 2)
				lim = (DECODE_CHUNK_FRAMES * 2) / ch;
			got = (size_t)drflac_read_pcm_frames_f32(dec->flac, lim, dec->raw_tmp);
			for (size_t i = 0; i < got; i++) {
				dst_stereo[i * 2] = dec->raw_tmp[i * ch];
				dst_stereo[i * 2 + 1] = dec->raw_tmp[i * ch + 1];
			}
		}
	} else if (dec->format == AUDIO_FMT_OGG) {
		int n = stb_vorbis_get_samples_float_interleaved(dec->ogg, 2, dst_stereo, (int)(max_frames * 2));
		if (n > 0)
			got = (size_t)n;
	} else if (dec->format == AUDIO_FMT_PCM && dec->bhs) {
		uint32_t bps = (uint32_t)(dec->raw_pcm_bits / 8);
		uint32_t bpf = bps * ch;
		if (bpf > 0) {
			size_t lim = max_frames;
			if (lim * bpf > sizeof(dec->raw_pcm_byte_buf))
				lim = sizeof(dec->raw_pcm_byte_buf) / bpf;
			size_t want_bytes = lim * bpf;
			if (dec->raw_pcm_bytes_rem > 0 && want_bytes > dec->raw_pcm_bytes_rem)
				want_bytes = (size_t)dec->raw_pcm_bytes_rem;
			size_t rbytes = bhs_read(dec->bhs, dec->raw_pcm_byte_buf, want_bytes);
			if (dec->raw_pcm_bytes_rem > 0) {
				if (rbytes >= dec->raw_pcm_bytes_rem)
					dec->raw_pcm_bytes_rem = 0;
				else
					dec->raw_pcm_bytes_rem -= rbytes;
			}
			got = rbytes / bpf;
			const uint8_t *p = dec->raw_pcm_byte_buf;
			for (size_t i = 0; i < got; i++) {
				float smp[2] = { 0.0f, 0.0f };
				for (uint32_t c = 0; c < ch; c++) {
					float v = 0.0f;
					if (dec->raw_pcm_bits == 16) {
						int16_t s = dec->raw_pcm_big_endian
						                ? (int16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1])
						                : (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
						v = (float)s * (1.0f / 32768.0f);
					} else if (dec->raw_pcm_bits == 24) {
						int32_t s = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] << 16);
						v = (float)s * (1.0f / 8388608.0f);
					} else if (dec->raw_pcm_bits == 8) {
						v = ((float)p[0] - 128.0f) * (1.0f / 128.0f);
					} else if (dec->raw_pcm_bits == 32 && dec->raw_pcm_float) {
						uint32_t u = rd_le32(p);
						memcpy(&v, &u, sizeof(v));
					} else if (dec->raw_pcm_bits == 32) {
						int32_t s = (int32_t)rd_le32(p);
						v = (float)s * (1.0f / 2147483648.0f);
					}
					if (c < 2)
						smp[c] = v;
					p += bps;
				}
				if (ch == 1)
					smp[1] = smp[0];
				dst_stereo[i * 2] = smp[0];
				dst_stereo[i * 2 + 1] = smp[1];
			}
		}
	}

	if (got == 0)
		dec->eof = true;
	else
		dec->decoded_src_frames += got;

	return got;
}

static bool decoder_seek_sec(ActiveDecoder *dec, double target_sec)
{
	if (!dec->opened || dec->sample_rate == 0)
		return false;
	if (dec->source == DEC_SRC_HTTP)
		return false;
	if (target_sec < 0.0)
		target_sec = 0.0;
	uint64_t target_frame = (uint64_t)(target_sec * (double)dec->sample_rate);
	if (dec->total_src_frames > 0 && target_frame >= dec->total_src_frames)
		target_frame = dec->total_src_frames > 1 ? dec->total_src_frames - 1 : 0;

	bool ok = false;
	switch (dec->format) {
	case AUDIO_FMT_MP3:
		ok = drmp3_seek_to_pcm_frame(&dec->mp3, target_frame) == DRMP3_TRUE;
		break;
	case AUDIO_FMT_WAV:
		ok = drwav_seek_to_pcm_frame(&dec->wav, target_frame) == DRWAV_TRUE;
		break;
	case AUDIO_FMT_FLAC:
		ok = drflac_seek_to_pcm_frame(dec->flac, target_frame) == DRFLAC_TRUE;
		break;
	case AUDIO_FMT_OGG:
		ok = stb_vorbis_seek(dec->ogg, (unsigned int)target_frame) != 0;
		break;
	default:
		break;
	}

	if (ok) {
		dec->decoded_src_frames = target_frame;
		dec->eof = false;
		dec->src_count = 0;
		dec->resample_pos = 0.0;
		dec->has_prev = false;
	}
	return ok;
}

// Produce up to max_out_frames of 48 kHz stereo float PCM
static size_t decoder_read_48k(ActiveDecoder *dec, float *out_stereo, size_t max_out_frames)
{
	if (!dec->opened)
		return 0;

	// Fast zero-overhead path when source is already 48000 Hz
	if (dec->sample_rate == AUDIO_OUT_RATE) {
		size_t chunk = max_out_frames < DECODE_CHUNK_FRAMES ? max_out_frames : DECODE_CHUNK_FRAMES;
		return decoder_read_src_stereo(dec, out_stereo, chunk);
	}

	size_t produced = 0;
	while (produced < max_out_frames) {
		if (dec->resample_pos >= (double)dec->src_count) {
			if (dec->src_count > 0) {
				dec->prev_l = dec->src_stereo[(dec->src_count - 1) * 2];
				dec->prev_r = dec->src_stereo[(dec->src_count - 1) * 2 + 1];
				dec->has_prev = true;
			}
			dec->resample_pos -= (double)dec->src_count;
			if (dec->resample_pos < 0.0)
				dec->resample_pos = 0.0;

			dec->src_count = decoder_read_src_stereo(dec, dec->src_stereo, DECODE_CHUNK_FRAMES);
			if (dec->src_count == 0)
				break;
		}

		size_t idx = (size_t)dec->resample_pos;
		float frac = (float)(dec->resample_pos - (double)idx);

		float l0, r0, l1, r1;
		if (idx == 0) {
			l0 = dec->has_prev ? dec->prev_l : dec->src_stereo[0];
			r0 = dec->has_prev ? dec->prev_r : dec->src_stereo[1];
			l1 = dec->src_stereo[0];
			r1 = dec->src_stereo[1];
		} else {
			l0 = dec->src_stereo[(idx - 1) * 2];
			r0 = dec->src_stereo[(idx - 1) * 2 + 1];
			l1 = dec->src_stereo[idx * 2];
			r1 = dec->src_stereo[idx * 2 + 1];
		}

		out_stereo[produced * 2] = l0 + (l1 - l0) * frac;
		out_stereo[produced * 2 + 1] = r0 + (r1 - r0) * frac;
		produced++;
		dec->resample_pos += dec->resample_step;
	}

	return produced;
}

// ---------------------------------------------------------------------------
// Main AudioEngine structure
// ---------------------------------------------------------------------------
struct AudioEngine {
	// Lock-free SPSC 48 kHz stereo PCM ring buffer (192000 stereo frames = 4.0 sec)
	float *ring;
	volatile uint32_t ring_write;
	volatile uint32_t ring_read;
	volatile int feeder_in_render;
	volatile int state_atomic;

	// Playback control flags
	volatile int running;
	volatile int paused;
	volatile int eq_preset;
	volatile float target_volume;
	float current_volume;

	// Position tracking in 48 kHz frames
	volatile uint64_t played_48k_frames;
	volatile uint64_t total_48k_frames;
	volatile int eof_reached;
	volatile int abort_stream;

	// Live PCM push mode (browser WebAudio -> ring buffer)
	pthread_mutex_t live_mutex;
	volatile int live_mode;
	uint32_t live_src_rate;
	double live_resample_step;
	double live_resample_pos;
	float live_prev_l;
	float live_prev_r;
	bool live_has_prev;

	// Real-time Karaoke microphone channel (lock-free SPSC ring to feeder)
	pthread_mutex_t mic_mutex;
	float *mic_ring;              // 8192 mono float samples (~170 ms, power-of-two)
	volatile uint32_t mic_write;  // monotonic counter; written ONLY by producer
	volatile uint32_t mic_read;   // monotonic counter; written ONLY by consumer (feeder)
	volatile int mic_active;
	volatile int mic_stop_req;    // producer asks feeder to drain mic ring safely
	volatile int mic_idle_frames; // counts 256-sample blocks with no new mic data
	volatile uint32_t mic_rx_pkts; // total non-empty mic packets pushed
	uint32_t mic_src_rate;
	double mic_resample_step;
	double mic_resample_pos;
	float mic_prev_s;
	bool mic_has_prev;

	// Up to 4 simultaneous phone microphones (v1.6.4). Channel 0 IS the legacy
	// single mic above (same ring/counters/state, zero behavior change when only
	// one phone is connected). Channels 1..3 are fully independent lock-free
	// SPSC rings with their own jitter priming, resampler, HP filter and volume.
	// The feeder sums every live channel into the same mono mic stem; the shared
	// echo/ducking/pulse path downstream is untouched. All producers serialize
	// on mic_mutex (short, non-blocking pushes), exactly like the legacy push.
	volatile int mic_chan_used[4];    // 1 = a phone connection owns this slot
	volatile int mic_chan_active[4];  // 1 = audio flowing on this slot
	volatile int mic_chan_stop_req[4]; // feeder drains this slot's ring safely
	volatile float mic_chan_vol[4];   // 0..1.8 per-channel volume (0 = legacy shared vol)
	volatile float mic_chan_level[4]; // live RMS envelope per channel (feeder writes)
	volatile uint32_t mic_chan_pkts[4];
	volatile int mic_chan_idle[4];    // blocks with no new data (auto-expire)
	float *mic_chan_ring[4];          // channels 1..3 rings (8192 mono each; [0] mirrors mic_ring)
	volatile uint32_t mic_chan_write[4];
	volatile uint32_t mic_chan_read[4];
	uint32_t mic_chan_src_rate[4];
	double mic_chan_resample_step[4];
	double mic_chan_resample_pos[4];
	float mic_chan_prev_s[4];
	bool mic_chan_has_prev[4];
	// Feeder-owned per-channel DSP state (channels 1..3; [0] mirrors legacy fields)
	bool mic_chan_primed[4];
	int mic_chan_underrun[4];
	float mic_chan_last[4];
	float mic_chan_xfade_from[4];
	int mic_chan_xfade_rem[4];
	float mic_chan_hp_in[4];
	float mic_chan_hp_out[4];
	float cur_k_mic_vol_chan[4];      // smoothed per-channel mic volume ramps

	volatile int karaoke_enabled;
	volatile float karaoke_music_vol;
	volatile float karaoke_mic_vol;
	volatile int karaoke_vocal_cut;
	volatile int karaoke_echo_level;
	volatile float mic_rms_level;
	// Karaoke accompaniment (v1.6.3) — config (UI/web thread writes, feeder reads atomically)
	volatile int karaoke_accomp;       // 1 = visual pulse follows the mic (default on)
	volatile int karaoke_duck;         // 1 = smooth music ducking while singing (default on)
	volatile int karaoke_duck_depth;   // 0..100 (% of max ducking; 50 ≈ -6 dB at full mic level)
	volatile int karaoke_sensitivity;  // 0..100 (% mic sensitivity; 50 = default threshold)
	volatile float karaoke_duck_gain;  // live smoothed gain written by feeder (1.0 = no ducking)
	// Karaoke music sync shift (v1.6.4) — config (UI/web/controller thread writes,
	// feeder reads atomically). Positive ms = music delayed behind the voice;
	// negative ms = music advanced. Range -2000..+2000, default 0.
	volatile int karaoke_music_shift_ms;

	// Feeder-owned Karaoke DSP state (zero locks)
	bool mic_primed;
	int mic_underrun_blocks;
	float mic_last_sample;
	float mic_xfade_from;
	int mic_xfade_rem;
	float cur_k_music_vol;
	float cur_k_mic_vol;
	float duck_gain;             // feeder-owned smoothed ducking gain (attack ~60 ms, release ~350 ms)
	float mic_env_fast;          // feeder-owned fast mic envelope for ducking detector
	// Music sync shift delay line (v1.6.4): feeder-owned, holds up to 96000 stereo
	// frames (2.0 s @ 48 kHz) so the music can be delayed behind the voice with a
	// clean ramp-in. shift_cur_frames slews smoothly toward the configured target;
	// negative values are applied as a smoothed skip-ahead of decoded music.
	float *music_delay;          // 96000 stereo frames (~768 KB) or NULL on alloc failure
	uint32_t delay_wr;           // feeder-owned write index (0..95999)
	uint32_t delay_rd;           // feeder-owned read index (0..95999)
	uint32_t delay_fill;         // frames currently buffered (<= shift_cur_frames while delaying)
	int32_t shift_cur_frames;    // smoothed current shift in frames (+delay / -advance)
	uint32_t skip_xfade_rem;     // remaining crossfade frames after an advance jump
	float skip_xfade_from_l;     // last output music sample before the jump (L)
	float skip_xfade_from_r;     // last output music sample before the jump (R)
	float music_last_l;          // last music-stem output sample (for click-free jumps)
	float music_last_r;
	float vocal_lp_state;      // ~220 Hz lowpass to keep bass intact during vocal cut
	float mic_hp_prev_in;      // ~90 Hz highpass to clean phone mic rumble
	float mic_hp_prev_out;
	float *echo_buf;           // 16384 mono floats (~341 ms at 48 kHz)
	uint32_t echo_pos;
	float echo_lp_state;

	// Command mailbox (UI -> Decoder thread)
	pthread_mutex_t cmd_mutex;
	bool cmd_play;
	bool cmd_play_mem;
	bool cmd_play_url;
	bool cmd_enter_live;
	bool cmd_stop;
	bool cmd_seek;
	bool cmd_reload_art;
	double cmd_seek_delta;
	char cmd_path[BROWSER_MAX_PATH];
	uint8_t *cmd_mem_buf;
	size_t cmd_mem_len;
	AudioFormat cmd_mem_fmt;
	char cmd_title[META_TEXT_MAX];
	char cmd_artist[META_TEXT_MAX];
	char cmd_album[META_TEXT_MAX];
	uint32_t cmd_live_rate;

	// Shared state + metadata + spectrum (protected by state_mutex for clean UI snapshot)
	pthread_mutex_t state_mutex;
	AudioState state;
	AudioFormat format;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t track_finished_seq;
	uint32_t meta_generation;
	char current_path[BROWSER_MAX_PATH];
	char error_msg[128];
	bool is_live_stream;
	char source_label[32];
	TrackMetadata meta;

	EqState eq;
	SpectrumAnalyzer spectrum;
	ActiveDecoder dec;

	float decode_out_buf[2048 * 2];

#ifndef WAVE360_HOST_TEST
	HANDLE decoder_thread;
	HANDLE feeder_thread;
	bool audio_opened;
#endif
};

static inline uint32_t ring_used(const AudioEngine *eng)
{
	uint32_t w = __atomic_load_n(&eng->ring_write, __ATOMIC_ACQUIRE);
	uint32_t r = __atomic_load_n(&eng->ring_read, __ATOMIC_ACQUIRE);
	return (w >= r) ? (w - r) : (AUDIO_RING_FRAMES - r + w);
}

static inline uint32_t ring_free(const AudioEngine *eng)
{
	return AUDIO_RING_FRAMES - 1 - ring_used(eng);
}

// Pause feeder and wait until any in-flight feeder_render_256 pass has exited
// before resetting ring indices or EQ biquad delay state.
static void feeder_quiesce_and_flush(AudioEngine *eng, bool reset_eq)
{
	__atomic_store_n(&eng->paused, 1, __ATOMIC_SEQ_CST);
	for (int spin = 0; spin < 100; spin++) {
		if (__atomic_load_n(&eng->feeder_in_render, __ATOMIC_SEQ_CST) == 0)
			break;
#ifndef WAVE360_HOST_TEST
		xsdk_thread_sleep(1);
#endif
	}
	__atomic_store_n(&eng->ring_write, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&eng->ring_read, 0u, __ATOMIC_RELEASE);
	// Music sync shift (v1.6.4): drop any buffered delayed music and restart the
	// slew from 0 so track changes / seeks / stops never leak old audio. The
	// configured target ms (karaoke_music_shift_ms) is intentionally kept.
	eng->delay_wr = 0;
	eng->delay_rd = 0;
	eng->delay_fill = 0;
	eng->shift_cur_frames = 0;
	eng->skip_xfade_rem = 0;
	eng->skip_xfade_from_l = 0.0f;
	eng->skip_xfade_from_r = 0.0f;
	eng->music_last_l = 0.0f;
	eng->music_last_r = 0.0f;
	if (reset_eq) {
		biquad_reset(&eng->eq.low);
		biquad_reset(&eng->eq.mid);
		biquad_reset(&eng->eq.high);
	}
	__sync_synchronize();
}

static void ring_push(AudioEngine *eng, const float *stereo, size_t frames)
{
	uint32_t w = __atomic_load_n(&eng->ring_write, __ATOMIC_RELAXED);
	for (size_t i = 0; i < frames; i++) {
		eng->ring[w * 2] = stereo[i * 2];
		eng->ring[w * 2 + 1] = stereo[i * 2 + 1];
		w++;
		if (w >= AUDIO_RING_FRAMES)
			w = 0;
	}
	__atomic_store_n(&eng->ring_write, w, __ATOMIC_RELEASE);
}

enum {
	KARAOKE_MIC_RING_FRAMES = 8192,
	KARAOKE_MIC_RING_MASK = 8191,
	KARAOKE_MIC_PREFILL_FRAMES = 1440, // 30 ms jitter prefill before unmuting
	KARAOKE_MIC_TARGET_FRAMES = 1920,  // 40 ms target queue depth after latency trim
	KARAOKE_MIC_MAX_FRAMES = 4320,     // 90 ms max queued latency before smooth catch-up
	KARAOKE_ECHO_FRAMES = 16384,
	KARAOKE_ECHO_MASK = 16383,
	// Music sync shift delay line (v1.6.4): 96000 stereo frames = 2.0 s @ 48 kHz,
	// exactly the max positive shift. Index wraps manually (not power of two).
	KARAOKE_MUSIC_DELAY_FRAMES = 96000,
	KARAOKE_MUSIC_DELAY_MAX_MS = 2000,
	// Slew limit while moving toward the target shift: ~48 frames per output frame
	// worth of musical time is far too fast; 8 frames/block (~42 ms per second of
	// audio) reaches 2000 ms in ~0.25 s of audio without audible stretching.
	KARAOKE_SHIFT_SLEW_PER_BLOCK = 96, // 2.0 ms of shift change per 5.33 ms block
};

static inline uint32_t mic_ring_used(const AudioEngine *eng)
{
	uint32_t w = __atomic_load_n(&eng->mic_write, __ATOMIC_ACQUIRE);
	uint32_t r = __atomic_load_n(&eng->mic_read, __ATOMIC_ACQUIRE);
	return w - r;
}

static inline uint32_t mic_ring_free(const AudioEngine *eng)
{
	uint32_t u = mic_ring_used(eng);
	return (u >= KARAOKE_MIC_RING_FRAMES) ? 0u : (KARAOKE_MIC_RING_FRAMES - u);
}

static void mic_ring_push(AudioEngine *eng, const float *mono, size_t frames)
{
	uint32_t w = __atomic_load_n(&eng->mic_write, __ATOMIC_RELAXED);
	for (size_t i = 0; i < frames; i++) {
		eng->mic_ring[w & KARAOKE_MIC_RING_MASK] = mono[i];
		w++;
	}
	__atomic_store_n(&eng->mic_write, w, __ATOMIC_RELEASE);
}

// Pull 256 samples, apply smooth volume + 3-band biquad EQ + soft limiter + update 24-band spectrum
static size_t feeder_render_256(AudioEngine *eng, float out_l[256], float out_r[256])
{
	__atomic_store_n(&eng->feeder_in_render, 1, __ATOMIC_SEQ_CST);

	int eq_want = eng->eq_preset;
	if (eq_want != eng->eq.configured_preset)
		eq_configure(&eng->eq, eq_want);

	bool music_playing = (!__atomic_load_n(&eng->paused, __ATOMIC_SEQ_CST) &&
	                      __atomic_load_n(&eng->state_atomic, __ATOMIC_ACQUIRE) == AUDIO_STATE_PLAYING);

	uint32_t mw = __atomic_load_n(&eng->mic_write, __ATOMIC_ACQUIRE);
	uint32_t mr = __atomic_load_n(&eng->mic_read, __ATOMIC_RELAXED);
	// Multi-mic (v1.6.4): channel 0 drains via the legacy stop flag; channels
	// 1..3 drain via their own flags. A stopped channel's ring is flushed so no
	// stale voice leaks into the next phone that takes the slot.
	if (__atomic_load_n(&eng->mic_chan_stop_req[0], __ATOMIC_ACQUIRE) != 0 ||
	    __atomic_load_n(&eng->mic_stop_req, __ATOMIC_ACQUIRE) != 0) {
		mr = mw;
		__atomic_store_n(&eng->mic_read, mr, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_chan_read[0], mr, __ATOMIC_RELEASE);
		eng->mic_primed = false;
		eng->mic_underrun_blocks = 0;
		eng->mic_last_sample = 0.0f;
		eng->mic_xfade_rem = 0;
		__atomic_store_n(&eng->mic_chan_stop_req[0], 0, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_stop_req, 0, __ATOMIC_RELEASE);
	}
	uint32_t mic_avail = eng->mic_ring ? (mw - mr) : 0u;
	for (int c = 1; c < 4; c++) {
		if (__atomic_load_n(&eng->mic_chan_stop_req[c], __ATOMIC_ACQUIRE) != 0) {
			uint32_t cw = __atomic_load_n(&eng->mic_chan_write[c], __ATOMIC_ACQUIRE);
			__atomic_store_n(&eng->mic_chan_read[c], cw, __ATOMIC_RELEASE);
			eng->mic_chan_primed[c] = false;
			eng->mic_chan_underrun[c] = 0;
			eng->mic_chan_last[c] = 0.0f;
			eng->mic_chan_xfade_rem[c] = 0;
			eng->mic_chan_level[c] = 0.0f;
			__atomic_store_n(&eng->mic_chan_stop_req[c], 0, __ATOMIC_RELEASE);
		}
	}
	bool mic_running = (__atomic_load_n(&eng->mic_active, __ATOMIC_ACQUIRE) != 0 || mic_avail > 0u);
	for (int c = 1; c < 4 && !mic_running; c++) {
		if (__atomic_load_n(&eng->mic_chan_active[c], __ATOMIC_ACQUIRE) != 0)
			mic_running = true;
	}
	if (!mic_running) {
		for (int c = 1; c < 4; c++) {
			if (eng->mic_chan_ring[c] &&
			    __atomic_load_n(&eng->mic_chan_write[c], __ATOMIC_ACQUIRE) !=
			    __atomic_load_n(&eng->mic_chan_read[c], __ATOMIC_ACQUIRE)) {
				mic_running = true;
				break;
			}
		}
	}

	if (!music_playing && !mic_running) {
		__atomic_store_n(&eng->feeder_in_render, 0, __ATOMIC_SEQ_CST);
		eng->mic_rms_level *= 0.80f;
		eng->mic_primed = false;
		eng->mic_last_sample = 0.0f;
		for (int c = 1; c < 4; c++) {
			eng->mic_chan_level[c] *= 0.80f;
			eng->mic_chan_primed[c] = false;
			eng->mic_chan_last[c] = 0.0f;
		}
		memset(out_l, 0, 256 * sizeof(float));
		memset(out_r, 0, 256 * sizeof(float));
		if (pthread_mutex_trylock(&eng->state_mutex) == 0) {
			spectrum_decay(&eng->spectrum);
			pthread_mutex_unlock(&eng->state_mutex);
		}
		return 0;
	}

	uint32_t avail = music_playing ? ring_used(eng) : 0;
	uint32_t r = __atomic_load_n(&eng->ring_read, __ATOMIC_RELAXED);

	float vol = eng->current_volume;
	float tgt = eng->target_volume;
	bool eq_active = (eq_want != 0);

	bool k_on = (__atomic_load_n(&eng->karaoke_enabled, __ATOMIC_ACQUIRE) != 0);
	int k_vcut = k_on ? __atomic_load_n(&eng->karaoke_vocal_cut, __ATOMIC_ACQUIRE) : 0;
	int k_echo = __atomic_load_n(&eng->karaoke_echo_level, __ATOMIC_ACQUIRE);
	// Music sync shift (v1.6.4): target in 48 kHz frames (48 frames/ms). The feeder
	// slews shift_cur_frames toward it in small steps so enabling/dragging the
	// slider never clicks: positive shift is absorbed by the delay line, negative
	// shift is applied as a smoothed skip-ahead of already-decoded music.
	int shift_ms = k_on ? __atomic_load_n(&eng->karaoke_music_shift_ms, __ATOMIC_ACQUIRE) : 0;
	if (shift_ms < -KARAOKE_MUSIC_DELAY_MAX_MS) shift_ms = -KARAOKE_MUSIC_DELAY_MAX_MS;
	if (shift_ms > KARAOKE_MUSIC_DELAY_MAX_MS) shift_ms = KARAOKE_MUSIC_DELAY_MAX_MS;
	int32_t shift_tgt_frames = (int32_t)shift_ms * 48;
	if (!eng->music_delay) shift_tgt_frames = 0; // alloc failed: stay glued (passthrough)
	{
		int32_t d = shift_tgt_frames - eng->shift_cur_frames;
		if (d > (int32_t)KARAOKE_SHIFT_SLEW_PER_BLOCK) d = (int32_t)KARAOKE_SHIFT_SLEW_PER_BLOCK;
		else if (d < -(int32_t)KARAOKE_SHIFT_SLEW_PER_BLOCK) d = -(int32_t)KARAOKE_SHIFT_SLEW_PER_BLOCK;
		eng->shift_cur_frames += d;
	}
	// Stage up to 256 music frames from the ring. When advancing (negative shift),
	// also discard up to -shift_cur_frames of already-heard timeline so the music
	// jumps ahead smoothly; discarded frames still count in played_48k_frames so
	// position/lyrics stay on the heard timeline.
	float stage_l[256];
	float stage_r[256];
	uint32_t take = 0;        // frames staged for THIS block's music stem
	uint32_t skipped = 0;     // frames discarded by an advance jump this block
	if (music_playing) {
		uint32_t want = 256;
		if (eng->shift_cur_frames < 0)
			want = 256u + (uint32_t)(-eng->shift_cur_frames > 65536 ? 65536 : -eng->shift_cur_frames);
		uint32_t pull = avail < want ? avail : want;
		// Never stage more than fits the delay line plus one output block.
		uint32_t stage_cap = KARAOKE_MUSIC_DELAY_FRAMES - eng->delay_fill;
		if (pull > stage_cap + 256u) pull = stage_cap + 256u;
		for (uint32_t i = 0; i < pull; i++) {
			stage_l[i] = eng->ring[r * 2];
			stage_r[i] = eng->ring[r * 2 + 1];
			r++;
			if (r >= AUDIO_RING_FRAMES)
				r = 0;
		}
		if (eng->shift_cur_frames < 0) {
			uint32_t adv = (uint32_t)(-eng->shift_cur_frames);
			skipped = pull < adv ? pull : adv;
			eng->shift_cur_frames += (int32_t)skipped;
			if (skipped > 0 && take == 0) {
				eng->skip_xfade_rem = 64;
				eng->skip_xfade_from_l = eng->music_last_l;
				eng->skip_xfade_from_r = eng->music_last_r;
			}
			take = pull - skipped;
		} else {
			take = pull;
		}
		// Positive shift: push staged frames into the delay line first, then the
		// music stem for this block is drawn from the head of the line (older
		// frames). The first shift_cur_frames are held back, so the music is
		// delayed behind the voice; mic path is completely untouched.
		if (eng->shift_cur_frames > 0 && eng->music_delay) {
			for (uint32_t i = 0; i < take; i++) {
				eng->music_delay[eng->delay_wr * 2] = stage_l[i];
				eng->music_delay[eng->delay_wr * 2 + 1] = stage_r[i];
				eng->delay_wr++;
				if (eng->delay_wr >= KARAOKE_MUSIC_DELAY_FRAMES)
					eng->delay_wr = 0;
			}
			eng->delay_fill += take;
			uint32_t hold = (uint32_t)eng->shift_cur_frames;
			// At EOF (ring drained) the hold is released so the buffered tail
			// plays out fully instead of being stranded in the delay line.
			uint32_t eff_hold = (avail == 0 && eng->eof_reached) ? 0u : hold;
			if (eng->delay_fill > eff_hold) {
				uint32_t can = eng->delay_fill - eff_hold;
				if (can > 256u) can = 256u;
				for (uint32_t i = 0; i < can; i++) {
					stage_l[i] = eng->music_delay[eng->delay_rd * 2];
					stage_r[i] = eng->music_delay[eng->delay_rd * 2 + 1];
					eng->delay_rd++;
					if (eng->delay_rd >= KARAOKE_MUSIC_DELAY_FRAMES)
						eng->delay_rd = 0;
				}
				eng->delay_fill -= can;
				take = can;
			} else {
				take = 0; // still filling the delay: music silent, mic continues
			}
		}
		// Tail drain (v1.6.4): ring empty but delay line still holds frames (EOF,
		// or shift reduced to 0 mid-track). Play the buffered frames out.
		if (take == 0 && eng->delay_fill > 0 && eng->music_delay &&
		    (eng->eof_reached || eng->shift_cur_frames <= 0)) {
			uint32_t can = eng->delay_fill > 256u ? 256u : eng->delay_fill;
			for (uint32_t i = 0; i < can; i++) {
				stage_l[i] = eng->music_delay[eng->delay_rd * 2];
				stage_r[i] = eng->music_delay[eng->delay_rd * 2 + 1];
				eng->delay_rd++;
				if (eng->delay_rd >= KARAOKE_MUSIC_DELAY_FRAMES)
					eng->delay_rd = 0;
			}
			eng->delay_fill -= can;
			take = can;
		}
	}
	// Accompaniment ducking (v1.6.3): only while Karaoke mode is on; target gain is
	// recomputed per 256-frame block from the smoothed mic RMS below. When Karaoke
	// is off (or ducking disabled) the target is 1.0 and the music path is untouched.
	bool k_duck_on = k_on && (__atomic_load_n(&eng->karaoke_duck, __ATOMIC_ACQUIRE) != 0);
	int k_duck_depth = __atomic_load_n(&eng->karaoke_duck_depth, __ATOMIC_ACQUIRE);
	int k_sens = __atomic_load_n(&eng->karaoke_sensitivity, __ATOMIC_ACQUIRE);
	if (k_duck_depth < 0) k_duck_depth = 0;
	if (k_duck_depth > 100) k_duck_depth = 100;
	if (k_sens < 0) k_sens = 0;
	if (k_sens > 100) k_sens = 100;
	// Max ducking depth: depth% of -12 dB floor (gain 0.25). Default 50% -> 0.5 (-6 dB).
	float duck_floor = 1.0f - 0.75f * ((float)k_duck_depth / 100.0f);
	// Mic threshold from sensitivity: 0% sens -> 0.30 (hard to trigger), 100% -> 0.02 (easy).
	float duck_thresh = 0.30f - 0.28f * ((float)k_sens / 100.0f);
	float duck_tgt = 1.0f;
	float duck_gain = eng->duck_gain;
	float mic_env = eng->mic_env_fast;
	float tgt_kmusic = k_on ? eng->karaoke_music_vol : 1.0f;
	float cur_kmusic = eng->cur_k_music_vol;
	float tgt_kmic = eng->karaoke_mic_vol;
	float cur_kmic = eng->cur_k_mic_vol;
	float vcut_amt = (k_vcut == 2) ? 0.94f : (k_vcut == 1) ? 0.58f : 0.0f;
	float echo_wet = (k_echo == 3) ? 0.42f : (k_echo == 2) ? 0.28f : (k_echo == 1) ? 0.16f : 0.0f;
	float echo_fb  = (k_echo == 3) ? 0.42f : (k_echo == 2) ? 0.30f : (k_echo == 1) ? 0.18f : 0.0f;

	// Consumer-side adaptive jitter buffer (zero producer/consumer race on mic_read)
	uint32_t mic_take = 0;
	bool mic_mr_dirty = false;
	if (mic_running) {
		if (!eng->mic_primed) {
			if (mic_avail >= KARAOKE_MIC_PREFILL_FRAMES) {
				eng->mic_primed = true;
				eng->mic_underrun_blocks = 0;
			}
		}
		if (eng->mic_primed) {
			if (mic_avail > KARAOKE_MIC_MAX_FRAMES) {
				mr = mw - KARAOKE_MIC_TARGET_FRAMES;
				mic_avail = KARAOKE_MIC_TARGET_FRAMES;
				eng->mic_xfade_from = eng->mic_last_sample;
				eng->mic_xfade_rem = 32;
				mic_mr_dirty = true;
			}
			mic_take = mic_avail < 256u ? mic_avail : 256u;
			if (mic_take == 0u) {
				eng->mic_underrun_blocks++;
				if (eng->mic_underrun_blocks >= 8)
					eng->mic_primed = false;
			} else {
				eng->mic_underrun_blocks = 0;
				mic_mr_dirty = true;
			}
		}
	}

	// v1.6.6: long singing pauses (or a briefly suspended phone capture)
	// must NEVER end the mic session by themselves. mic_active is cleared
	// only by an explicit stop/release (mic_stop / WS slot release).
	// After ~2.0 s with no samples we merely disarm the jitter buffer so
	// the next packet re-primes cleanly (30 ms prefill, no click) while
	// the session, panel and TV status stay "live".
	if (mic_take > 0) {
		__atomic_store_n(&eng->mic_idle_frames, 0, __ATOMIC_RELAXED);
	} else if (mic_running) {
		int idle = __atomic_add_fetch(&eng->mic_idle_frames, 1, __ATOMIC_RELAXED);
		if (idle > 375) {
			eng->mic_primed = false;
			__atomic_store_n(&eng->mic_idle_frames, 0, __ATOMIC_RELAXED);
		}
	}

	// Multi-mic jitter buffers for channels 1..3 (v1.6.4): identical adaptive
	// logic to channel 0 (prefill 30 ms, trim to 40 ms above 90 ms, underrun
	// decay, ~2 s auto-expire). Each channel keeps its own read cursor.
	uint32_t chan_take[4];
	uint32_t chan_read_cur[4];
	bool chan_mr_dirty[4];
	bool chan_running[4];
	float chan_vol[4];
	for (int c = 0; c < 4; c++) {
		chan_take[c] = 0;
		chan_read_cur[c] = 0;
		chan_mr_dirty[c] = false;
		chan_running[c] = false;
		chan_vol[c] = 0.0f;
	}
	chan_take[0] = mic_take;
	chan_read_cur[0] = mr;
	chan_mr_dirty[0] = mic_mr_dirty;
	chan_running[0] = mic_running;
	chan_vol[0] = cur_kmic;
	for (int c = 1; c < 4; c++) {
		if (!eng->mic_chan_ring[c])
			continue;
		uint32_t cw = __atomic_load_n(&eng->mic_chan_write[c], __ATOMIC_ACQUIRE);
		uint32_t cr = __atomic_load_n(&eng->mic_chan_read[c], __ATOMIC_RELAXED);
		uint32_t cavail = cw - cr;
		bool crun = (__atomic_load_n(&eng->mic_chan_active[c], __ATOMIC_ACQUIRE) != 0 || cavail > 0u);
		if (!crun) {
			eng->mic_chan_level[c] *= 0.80f;
			continue;
		}
		if (!eng->mic_chan_primed[c]) {
			if (cavail >= KARAOKE_MIC_PREFILL_FRAMES) {
				eng->mic_chan_primed[c] = true;
				eng->mic_chan_underrun[c] = 0;
			}
		}
		if (eng->mic_chan_primed[c]) {
			if (cavail > KARAOKE_MIC_MAX_FRAMES) {
				cr = cw - KARAOKE_MIC_TARGET_FRAMES;
				cavail = KARAOKE_MIC_TARGET_FRAMES;
				eng->mic_chan_xfade_from[c] = eng->mic_chan_last[c];
				eng->mic_chan_xfade_rem[c] = 32;
				chan_mr_dirty[c] = true;
			}
			uint32_t ct = cavail < 256u ? cavail : 256u;
			if (ct == 0u) {
				eng->mic_chan_underrun[c]++;
				if (eng->mic_chan_underrun[c] >= 8)
					eng->mic_chan_primed[c] = false;
			} else {
				eng->mic_chan_underrun[c] = 0;
				chan_mr_dirty[c] = true;
			}
			chan_take[c] = ct;
		}
		// v1.6.6: silence/pauses never clear mic_chan_active (see channel 0
		// note above); only disarm the jitter buffer for a clean re-prime.
		if (chan_take[c] > 0) {
			__atomic_store_n(&eng->mic_chan_idle[c], 0, __ATOMIC_RELAXED);
		} else {
			int idle = __atomic_add_fetch(&eng->mic_chan_idle[c], 1, __ATOMIC_RELAXED);
			if (idle > 375) {
				eng->mic_chan_primed[c] = false;
				__atomic_store_n(&eng->mic_chan_idle[c], 0, __ATOMIC_RELAXED);
			}
		}
		chan_read_cur[c] = cr;
		chan_running[c] = crun;
		float cv_tgt = eng->mic_chan_vol[c]; // plain volatile float (gcc rejects __atomic on volatile float*)
		eng->cur_k_mic_vol_chan[c] += (cv_tgt - eng->cur_k_mic_vol_chan[c]) * 0.006f;
		chan_vol[c] = eng->cur_k_mic_vol_chan[c];
		if (crun)
			mic_running = true;
	}

	float vlp = eng->vocal_lp_state;
	float mhp_in = eng->mic_hp_prev_in;
	float mhp_out = eng->mic_hp_prev_out;
	float elp = eng->echo_lp_state;
	uint32_t epos = eng->echo_pos;
	float last_ms = eng->mic_last_sample;
	float xf_from = eng->mic_xfade_from;
	int xf_rem = eng->mic_xfade_rem;
	float mic_sq_sum = 0.0f;
	float chan_sq_sum[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // per-channel RMS (v1.6.4)
	// v1.6.4: also render while the delay tail is still playing out at EOF.
	uint32_t render_n = (mic_running || take > 0 || eng->delay_fill > 0 || skipped > 0) ? 256 : 0;

	for (uint32_t i = 0; i < render_n; i++) {
		// Smooth de-zippered volume ramps (~25 ms)
		vol += (tgt - vol) * 0.004f;
		cur_kmusic += (tgt_kmusic - cur_kmusic) * 0.006f;
		cur_kmic += (tgt_kmic - cur_kmic) * 0.006f;
		// Smooth ducking gain per sample: attack ~60 ms, release ~350 ms at 48 kHz.
		// Per-sample smoothing guarantees no clicks/pumping (zipper-free gain).
		if (duck_gain < duck_tgt)
			duck_gain += (duck_tgt - duck_gain) * 0.00035f;
		else
			duck_gain += (duck_tgt - duck_gain) * 0.00006f;
		if (duck_gain < 0.0f) duck_gain = 0.0f;
		if (duck_gain > 1.0f) duck_gain = 1.0f;

		float l = 0.0f;
		float r_s = 0.0f;
		if (i < take) {
			// Music stem from the shift staging buffer (v1.6.4): identical to the
			// direct ring read when shift is 0; delayed/advanced otherwise.
			l = stage_l[i];
			r_s = stage_r[i];
			if (eng->skip_xfade_rem > 0) {
				float a = (float)(64u - eng->skip_xfade_rem) * (1.0f / 64.0f);
				l = eng->skip_xfade_from_l + (l - eng->skip_xfade_from_l) * a;
				r_s = eng->skip_xfade_from_r + (r_s - eng->skip_xfade_from_r) * a;
				eng->skip_xfade_rem--;
			}
			eng->music_last_l = l;
			eng->music_last_r = r_s;

			if (eq_active) {
				biquad_process_stereo(&eng->eq.low, &l, &r_s);
				biquad_process_stereo(&eng->eq.mid, &l, &r_s);
				biquad_process_stereo(&eng->eq.high, &l, &r_s);
			}

			if (vcut_amt > 0.001f) {
				// Center-channel vocal cut preserving bass below ~220 Hz (alpha = 0.028 at 48 kHz)
				float center = 0.5f * (l + r_s);
				vlp += 0.028f * (center - vlp);
				float vocal_band = center - vlp;
				l -= vocal_band * vcut_amt;
				r_s -= vocal_band * vcut_amt;
			}

			// Ducking applies ONLY to the music stem (never to the mic path/volume).
			float m_gain = vol * cur_kmusic * duck_gain;
			l *= m_gain;
			r_s *= m_gain;
		}

		float mic_out = 0.0f;
		if (mic_running) {
			float ms = 0.0f;
			if (i < mic_take) {
				ms = eng->mic_ring[mr & KARAOKE_MIC_RING_MASK];
				mr++;
				if (xf_rem > 0) {
					float a = (float)(32 - xf_rem) * (1.0f / 32.0f);
					ms = xf_from + (ms - xf_from) * a;
					xf_rem--;
				}
				last_ms = ms;
			} else {
				// Smooth decay across brief Wi-Fi jitter underruns to avoid harsh clicks
				last_ms *= 0.94f;
				ms = last_ms;
			}
			// Gentle ~90 Hz highpass (R = 0.988 at 48 kHz) removes phone handling rumble
			float hp = 0.988f * (mhp_out + ms - mhp_in);
			mhp_in = ms;
			mhp_out = hp;

			float dry = hp * cur_kmic;
			chan_sq_sum[0] += dry * dry; // channel-0 VU (v1.6.4)

			// Multi-mic sum (v1.6.4): add channels 1..3 (independent rings, HP
			// filters and volumes) into the same dry stem. Channel 0 above is
			// untouched. The summed stem then flows through the shared echo,
			// RMS envelope and ducking detector exactly as before.
			for (int c = 1; c < 4; c++) {
				if (!chan_running[c])
					continue;
				float cs = 0.0f;
				if (i < chan_take[c]) {
					cs = eng->mic_chan_ring[c][chan_read_cur[c] & KARAOKE_MIC_RING_MASK];
					chan_read_cur[c]++;
					if (eng->mic_chan_xfade_rem[c] > 0) {
						float ca = (float)(32 - eng->mic_chan_xfade_rem[c]) * (1.0f / 32.0f);
						cs = eng->mic_chan_xfade_from[c] +
						     (cs - eng->mic_chan_xfade_from[c]) * ca;
						eng->mic_chan_xfade_rem[c]--;
					}
					eng->mic_chan_last[c] = cs;
				} else {
					eng->mic_chan_last[c] *= 0.94f;
					cs = eng->mic_chan_last[c];
				}
				float chp = 0.988f * (eng->mic_chan_hp_out[c] + cs - eng->mic_chan_hp_in[c]);
				eng->mic_chan_hp_in[c] = cs;
				eng->mic_chan_hp_out[c] = chp;
				float cdry = chp * chan_vol[c];
				dry += cdry;
				chan_sq_sum[c] += cdry * cdry;
			}

			mic_sq_sum += dry * dry; // combined stem RMS (v1.6.4: all phones)

			if (eng->echo_buf) {
				// 2-tap warm karaoke echo: ~135 ms (6480) + more
				float tap1 = eng->echo_buf[(epos - 6480u) & KARAOKE_ECHO_MASK];
				float tap2 = eng->echo_buf[(epos - 12480u) & KARAOKE_ECHO_MASK];
				float wet_raw = tap1 * 0.65f + tap2 * 0.35f;
				elp += 0.32f * (wet_raw - elp); // warm lowpass damping on echoes
				eng->echo_buf[epos] = (echo_wet > 0.001f) ? (dry + elp * echo_fb) : 0.0f;
				epos = (epos + 1u) & KARAOKE_ECHO_MASK;
				mic_out = dry + elp * echo_wet;
			} else {
				mic_out = dry;
			}
		}

		out_l[i] = soft_limit(l + mic_out);
		out_r[i] = soft_limit(r_s + mic_out);
	}

	eng->current_volume = vol;
	eng->cur_k_music_vol = cur_kmusic;
	eng->cur_k_mic_vol = cur_kmic;
	eng->vocal_lp_state = vlp;
	eng->mic_hp_prev_in = mhp_in;
	eng->mic_hp_prev_out = mhp_out;
	eng->echo_lp_state = elp;
	eng->echo_pos = epos;
	eng->mic_last_sample = last_ms;
	eng->mic_xfade_from = xf_from;
	eng->mic_xfade_rem = xf_rem;
	eng->duck_gain = duck_gain;
	eng->mic_env_fast = mic_env;
	eng->karaoke_duck_gain = duck_gain;

	if (take > 0 || skipped > 0)
		__atomic_store_n(&eng->ring_read, r, __ATOMIC_RELEASE);
	if (mic_mr_dirty)
		__atomic_store_n(&eng->mic_read, mr, __ATOMIC_RELEASE);
	eng->mic_chan_last[0] = last_ms;
	for (int c = 1; c < 4; c++) {
		if (chan_mr_dirty[c])
			__atomic_store_n(&eng->mic_chan_read[c], chan_read_cur[c], __ATOMIC_RELEASE);
		// Per-channel VU envelope for the phone panel + TV pulse (v1.6.4).
		float crms = sqrtf(chan_sq_sum[c] / 256.0f) * 2.8f;
		if (crms > 1.0f) crms = 1.0f;
		eng->mic_chan_level[c] = eng->mic_chan_level[c] * 0.65f + crms * 0.35f;
	}

	if (mic_running) {
		float rms = sqrtf(mic_sq_sum / 256.0f) * 2.8f;
		if (rms > 1.0f) rms = 1.0f;
		eng->mic_rms_level = eng->mic_rms_level * 0.65f + rms * 0.35f;
		// Ducking detector: fast-attack/slow-release envelope of the same RMS.
		// Above threshold -> duck toward duck_floor (more level = deeper duck);
		// below threshold -> target back to 1.0 (release smoothed per-sample above).
		if (rms > mic_env)
			mic_env += (rms - mic_env) * 0.45f;
		else
			mic_env += (rms - mic_env) * 0.06f;
		if (k_duck_on && mic_env > duck_thresh) {
			float duck_amt = (mic_env - duck_thresh) / (1.0f - duck_thresh);
			if (duck_amt > 1.0f) duck_amt = 1.0f;
			duck_tgt = 1.0f - duck_amt * (1.0f - duck_floor);
		} else {
			duck_tgt = 1.0f;
		}
	} else {
		eng->mic_rms_level *= 0.80f;
		mic_env *= 0.85f;
		duck_tgt = 1.0f;
	}
	eng->duck_gain = duck_gain;
	eng->mic_env_fast = mic_env;
	// Keep legacy mirrors of channel 0 in sync (v1.6.5): re-read mic_write
	// so a producer burst during this block is never overwritten with the
	// stale snapshot taken at block start (that clobber, together with the
	// v1.6.4 push counters, silenced the mic in v1.6.4).
	__atomic_store_n(&eng->mic_chan_write[0],
		__atomic_load_n(&eng->mic_write, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
	__atomic_store_n(&eng->mic_chan_read[0], mr, __ATOMIC_RELAXED);
	{ float r0 = sqrtf(chan_sq_sum[0] / 256.0f) * 2.8f; if (r0 > 1.0f) r0 = 1.0f; eng->mic_chan_level[0] = eng->mic_chan_level[0] * 0.65f + r0 * 0.35f; }
	eng->mic_chan_primed[0] = eng->mic_primed;

	if (take > 0 || skipped > 0 || eng->delay_fill > 0 || mic_running) {
		// Position counts the HEARD timeline (v1.6.4): music frames actually
		// output + frames skipped by an advance jump. Frames merely pushed into
		// the delay line are NOT counted until they come out, so lyrics, the
		// progress bar and the beat pulse all follow the shifted music.
		eng->played_48k_frames += (uint64_t)take + (uint64_t)skipped;
		__atomic_store_n(&eng->feeder_in_render, 0, __ATOMIC_SEQ_CST);
		// EOF only after the delay tail has fully played out (v1.6.4).
		bool need_eof = (music_playing && take == 0 && skipped == 0 &&
		                 eng->delay_fill == 0 && eng->eof_reached);
		if (need_eof) {
			pthread_mutex_lock(&eng->state_mutex);
			spectrum_analyze_256(&eng->spectrum, out_l, out_r);
			if (eng->state == AUDIO_STATE_PLAYING) {
				eng->state = AUDIO_STATE_STOPPED;
				__atomic_store_n(&eng->state_atomic, AUDIO_STATE_STOPPED, __ATOMIC_RELEASE);
				eng->track_finished_seq++;
			}
			pthread_mutex_unlock(&eng->state_mutex);
		} else if (pthread_mutex_trylock(&eng->state_mutex) == 0) {
			spectrum_analyze_256(&eng->spectrum, out_l, out_r);
			pthread_mutex_unlock(&eng->state_mutex);
		}
	} else {
		__atomic_store_n(&eng->feeder_in_render, 0, __ATOMIC_SEQ_CST);
		if (eng->eof_reached) {
			pthread_mutex_lock(&eng->state_mutex);
			spectrum_decay(&eng->spectrum);
			if (eng->state == AUDIO_STATE_PLAYING) {
				eng->state = AUDIO_STATE_STOPPED;
				__atomic_store_n(&eng->state_atomic, AUDIO_STATE_STOPPED, __ATOMIC_RELEASE);
				eng->track_finished_seq++;
			}
			pthread_mutex_unlock(&eng->state_mutex);
		} else if (pthread_mutex_trylock(&eng->state_mutex) == 0) {
			spectrum_decay(&eng->spectrum);
			pthread_mutex_unlock(&eng->state_mutex);
		}
	}

	return take + skipped;
}

static void decoder_handle_open(AudioEngine *eng, const char *path)
{
	pthread_mutex_lock(&eng->live_mutex);
	__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&eng->live_mutex);

	pthread_mutex_lock(&eng->state_mutex);
	eng->state = AUDIO_STATE_LOADING;
	__atomic_store_n(&eng->state_atomic, AUDIO_STATE_LOADING, __ATOMIC_RELEASE);
	snprintf(eng->current_path, sizeof(eng->current_path), "%s", path);
	eng->error_msg[0] = '\0';
	eng->is_live_stream = false;
	snprintf(eng->source_label, sizeof(eng->source_label), "USB / DISCO");
	pthread_mutex_unlock(&eng->state_mutex);

	feeder_quiesce_and_flush(eng, true);

	TrackMetadata new_meta;
	memset(&new_meta, 0, sizeof(new_meta));
	TrackMetadata old_meta;
	memset(&old_meta, 0, sizeof(old_meta));
	char err[128] = { 0 };

	bool ok = decoder_open(&eng->dec, path, &new_meta, err, sizeof(err));

	pthread_mutex_lock(&eng->state_mutex);
	if (ok) {
		old_meta = eng->meta;
		eng->meta = new_meta;
		eng->meta_generation++;
		eng->format = eng->dec.format;
		eng->sample_rate = eng->dec.sample_rate;
		eng->channels = eng->dec.channels;
		eng->played_48k_frames = 0;
		eng->total_48k_frames =
			(uint64_t)((double)eng->dec.total_src_frames * (double)AUDIO_OUT_RATE / (double)eng->dec.sample_rate);
		eng->eof_reached = 0;
	} else {
		old_meta = new_meta;
		snprintf(eng->error_msg, sizeof(eng->error_msg), "%s", err);
		eng->state = AUDIO_STATE_ERROR;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_ERROR, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&eng->state_mutex);
	metadata_free(&old_meta);

	if (ok) {
		// Pre-fill 0.25s of PCM before unpausing so playback starts cleanly with zero pop
		for (int pre = 0; pre < 8; pre++) {
			if (ring_free(eng) < 2048)
				break;
			size_t n = decoder_read_48k(&eng->dec, eng->decode_out_buf, 1536);
			if (n == 0) {
				eng->eof_reached = 1;
				break;
			}
			ring_push(eng, eng->decode_out_buf, n);
		}
		pthread_mutex_lock(&eng->state_mutex);
		eng->state = AUDIO_STATE_PLAYING;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&eng->state_mutex);
		__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
	}
}

static void decoder_handle_open_memory(
	AudioEngine *eng, uint8_t *owned_buf, size_t len, AudioFormat fmt,
	const char *display_name, const char *artist_opt)
{
	pthread_mutex_lock(&eng->live_mutex);
	__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&eng->live_mutex);

	pthread_mutex_lock(&eng->state_mutex);
	eng->state = AUDIO_STATE_LOADING;
	__atomic_store_n(&eng->state_atomic, AUDIO_STATE_LOADING, __ATOMIC_RELEASE);
	snprintf(eng->current_path, sizeof(eng->current_path), "wifi://%s",
		(display_name && display_name[0]) ? display_name : "celular");
	eng->error_msg[0] = '\0';
	eng->is_live_stream = false;
	snprintf(eng->source_label, sizeof(eng->source_label), "CELULAR WI-FI");
	pthread_mutex_unlock(&eng->state_mutex);

	feeder_quiesce_and_flush(eng, true);

	TrackMetadata new_meta;
	memset(&new_meta, 0, sizeof(new_meta));
	TrackMetadata old_meta;
	memset(&old_meta, 0, sizeof(old_meta));
	char err[128] = { 0 };

	bool ok = decoder_open_memory(&eng->dec, owned_buf, len, fmt, display_name, artist_opt, &new_meta, err, sizeof(err));

	pthread_mutex_lock(&eng->state_mutex);
	if (ok) {
		old_meta = eng->meta;
		eng->meta = new_meta;
		eng->meta_generation++;
		eng->format = eng->dec.format;
		eng->sample_rate = eng->dec.sample_rate;
		eng->channels = eng->dec.channels;
		eng->played_48k_frames = 0;
		eng->total_48k_frames =
			(uint64_t)((double)eng->dec.total_src_frames * (double)AUDIO_OUT_RATE / (double)eng->dec.sample_rate);
		eng->eof_reached = 0;
	} else {
		old_meta = new_meta;
		snprintf(eng->error_msg, sizeof(eng->error_msg), "%s", err);
		eng->state = AUDIO_STATE_ERROR;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_ERROR, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&eng->state_mutex);
	metadata_free(&old_meta);

	if (ok) {
		for (int pre = 0; pre < 8; pre++) {
			if (ring_free(eng) < 2048)
				break;
			size_t n = decoder_read_48k(&eng->dec, eng->decode_out_buf, 1536);
			if (n == 0) {
				eng->eof_reached = 1;
				break;
			}
			ring_push(eng, eng->decode_out_buf, n);
		}
		pthread_mutex_lock(&eng->state_mutex);
		eng->state = AUDIO_STATE_PLAYING;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&eng->state_mutex);
		__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
	}
}

static void decoder_handle_open_url(
	AudioEngine *eng, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt)
{
	pthread_mutex_lock(&eng->live_mutex);
	__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&eng->live_mutex);

	__atomic_store_n(&eng->abort_stream, 0, __ATOMIC_SEQ_CST);

	pthread_mutex_lock(&eng->state_mutex);
	eng->state = AUDIO_STATE_LOADING;
	__atomic_store_n(&eng->state_atomic, AUDIO_STATE_LOADING, __ATOMIC_RELEASE);
	snprintf(eng->current_path, sizeof(eng->current_path), "%s", url ? url : "");
	eng->error_msg[0] = '\0';
	eng->is_live_stream = true;
	snprintf(eng->source_label, sizeof(eng->source_label), "DLNA / STREAM");
	pthread_mutex_unlock(&eng->state_mutex);

	feeder_quiesce_and_flush(eng, true);

	TrackMetadata new_meta;
	memset(&new_meta, 0, sizeof(new_meta));
	TrackMetadata old_meta;
	memset(&old_meta, 0, sizeof(old_meta));
	char err[128] = { 0 };

	bool ok = decoder_open_http(
		&eng->dec, url, title_opt, artist_opt, album_opt, &eng->abort_stream, &new_meta, err, sizeof(err));

	pthread_mutex_lock(&eng->state_mutex);
	if (ok) {
		old_meta = eng->meta;
		eng->meta = new_meta;
		eng->meta_generation++;
		eng->format = eng->dec.format;
		eng->sample_rate = eng->dec.sample_rate;
		eng->channels = eng->dec.channels;
		eng->played_48k_frames = 0;
		eng->total_48k_frames = (eng->dec.total_src_frames > 0)
		                            ? (uint64_t)((double)eng->dec.total_src_frames * (double)AUDIO_OUT_RATE /
		                                         (double)eng->dec.sample_rate)
		                            : 0;
		eng->is_live_stream = (eng->total_48k_frames == 0);
		eng->eof_reached = 0;
	} else {
		old_meta = new_meta;
		if (__atomic_load_n(&eng->abort_stream, __ATOMIC_ACQUIRE) == 0) {
			snprintf(eng->error_msg, sizeof(eng->error_msg), "%s", err);
			eng->state = AUDIO_STATE_ERROR;
			__atomic_store_n(&eng->state_atomic, AUDIO_STATE_ERROR, __ATOMIC_RELEASE);
		}
	}
	pthread_mutex_unlock(&eng->state_mutex);
	metadata_free(&old_meta);

	if (ok) {
		// Small 0.12s prefill for low-latency live DLNA / AirMusic / BubbleUPnP streaming
		for (int pre = 0; pre < 4; pre++) {
			if (ring_free(eng) < 2048 || __atomic_load_n(&eng->abort_stream, __ATOMIC_ACQUIRE) != 0)
				break;
			size_t n = decoder_read_48k(&eng->dec, eng->decode_out_buf, 1536);
			if (n == 0) {
				eng->eof_reached = 1;
				break;
			}
			ring_push(eng, eng->decode_out_buf, n);
		}
		if (__atomic_load_n(&eng->abort_stream, __ATOMIC_ACQUIRE) == 0) {
			pthread_mutex_lock(&eng->state_mutex);
			eng->state = AUDIO_STATE_PLAYING;
			__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
			pthread_mutex_unlock(&eng->state_mutex);
			__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
		}
	}
}

static void decoder_handle_enter_live(AudioEngine *eng, const char *title, const char *artist, uint32_t src_rate)
{
	pthread_mutex_lock(&eng->live_mutex);
	__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
	feeder_quiesce_and_flush(eng, true);
	decoder_close(&eng->dec);

	if (src_rate < 8000 || src_rate > 192000)
		src_rate = AUDIO_OUT_RATE;
	eng->live_src_rate = src_rate;
	eng->live_resample_step = (double)src_rate / (double)AUDIO_OUT_RATE;
	eng->live_resample_pos = 0.0;
	eng->live_has_prev = false;
	eng->live_prev_l = eng->live_prev_r = 0.0f;

	TrackMetadata new_meta;
	metadata_init_default(&new_meta, (title && title[0]) ? title : "Áudio ao Vivo do Celular");
	snprintf(new_meta.artist, sizeof(new_meta.artist), "%s",
		(artist && artist[0]) ? artist : "Transmitido do Celular (Wi-Fi)");
	snprintf(new_meta.album, sizeof(new_meta.album), "Celestrino Cast Ao Vivo");
	new_meta.accent_r = 0.22f;
	new_meta.accent_g = 0.85f;
	new_meta.accent_b = 0.65f;

	TrackMetadata old_meta;
	memset(&old_meta, 0, sizeof(old_meta));

	pthread_mutex_lock(&eng->state_mutex);
	old_meta = eng->meta;
	eng->meta = new_meta;
	eng->meta_generation++;
	eng->format = AUDIO_FMT_PCM;
	eng->sample_rate = src_rate;
	eng->channels = 2;
	eng->played_48k_frames = 0;
	eng->total_48k_frames = 0;
	eng->eof_reached = 0;
	eng->is_live_stream = true;
	snprintf(eng->current_path, sizeof(eng->current_path), "wifi-live://%s",
		(title && title[0]) ? title : "stream");
	snprintf(eng->source_label, sizeof(eng->source_label), "CELULAR AO VIVO");
	eng->error_msg[0] = '\0';
	eng->state = AUDIO_STATE_PLAYING;
	__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&eng->state_mutex);
	metadata_free(&old_meta);

	__atomic_store_n(&eng->live_mode, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&eng->live_mutex);
}

#ifndef WAVE360_HOST_TEST
static uint32_t decoder_thread_entry(void *ctx)
{
	AudioEngine *eng = (AudioEngine *)ctx;

	while (eng->running) {
		bool do_play = false;
		bool do_play_mem = false;
		bool do_play_url = false;
		bool do_enter_live = false;
		bool do_stop = false;
		bool do_seek = false;
		bool do_reload_art = false;
		double seek_delta = 0.0;
		char next_path[BROWSER_MAX_PATH];
		next_path[0] = '\0';
		uint8_t *next_mem = NULL;
		size_t next_mem_len = 0;
		AudioFormat next_mem_fmt = AUDIO_FMT_NONE;
		char next_title[META_TEXT_MAX];
		char next_artist[META_TEXT_MAX];
		char next_album[META_TEXT_MAX];
		uint32_t next_live_rate = AUDIO_OUT_RATE;
		next_title[0] = next_artist[0] = next_album[0] = '\0';

		pthread_mutex_lock(&eng->cmd_mutex);
		if (eng->cmd_stop) {
			do_stop = true;
			eng->cmd_stop = false;
			eng->cmd_play = false;
			eng->cmd_play_mem = false;
			eng->cmd_play_url = false;
			eng->cmd_enter_live = false;
			if (eng->cmd_mem_buf) {
				free(eng->cmd_mem_buf);
				eng->cmd_mem_buf = NULL;
				eng->cmd_mem_len = 0;
			}
			eng->cmd_seek = false;
		} else if (eng->cmd_play) {
			do_play = true;
			snprintf(next_path, sizeof(next_path), "%s", eng->cmd_path);
			eng->cmd_play = false;
			eng->cmd_seek = false;
		} else if (eng->cmd_play_mem) {
			do_play_mem = true;
			next_mem = eng->cmd_mem_buf;
			next_mem_len = eng->cmd_mem_len;
			next_mem_fmt = eng->cmd_mem_fmt;
			snprintf(next_title, sizeof(next_title), "%s", eng->cmd_title);
			snprintf(next_artist, sizeof(next_artist), "%s", eng->cmd_artist);
			eng->cmd_mem_buf = NULL;
			eng->cmd_mem_len = 0;
			eng->cmd_play_mem = false;
			eng->cmd_seek = false;
		} else if (eng->cmd_play_url) {
			do_play_url = true;
			snprintf(next_path, sizeof(next_path), "%s", eng->cmd_path);
			snprintf(next_title, sizeof(next_title), "%s", eng->cmd_title);
			snprintf(next_artist, sizeof(next_artist), "%s", eng->cmd_artist);
			snprintf(next_album, sizeof(next_album), "%s", eng->cmd_album);
			eng->cmd_play_url = false;
			eng->cmd_seek = false;
		} else if (eng->cmd_enter_live) {
			do_enter_live = true;
			snprintf(next_title, sizeof(next_title), "%s", eng->cmd_title);
			snprintf(next_artist, sizeof(next_artist), "%s", eng->cmd_artist);
			next_live_rate = eng->cmd_live_rate;
			eng->cmd_enter_live = false;
			eng->cmd_seek = false;
		} else if (eng->cmd_seek) {
				do_seek = true;
				seek_delta = eng->cmd_seek_delta;
				eng->cmd_seek = false;
			} else if (eng->cmd_reload_art) {
				do_reload_art = true;
				eng->cmd_reload_art = false;
			}
			pthread_mutex_unlock(&eng->cmd_mutex);

		if (do_stop) {
			pthread_mutex_lock(&eng->live_mutex);
			__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
			pthread_mutex_unlock(&eng->live_mutex);
			feeder_quiesce_and_flush(eng, true);
			decoder_close(&eng->dec);
			pthread_mutex_lock(&eng->state_mutex);
			eng->state = AUDIO_STATE_STOPPED;
			__atomic_store_n(&eng->state_atomic, AUDIO_STATE_STOPPED, __ATOMIC_RELEASE);
			eng->played_48k_frames = 0;
			eng->eof_reached = 0;
			eng->is_live_stream = false;
			pthread_mutex_unlock(&eng->state_mutex);
			continue;
		}

		if (do_play) {
			decoder_handle_open(eng, next_path);
			continue;
		}

		if (do_play_mem) {
			decoder_handle_open_memory(eng, next_mem, next_mem_len, next_mem_fmt, next_title, next_artist);
			continue;
		}

		if (do_play_url) {
			decoder_handle_open_url(eng, next_path, next_title, next_artist, next_album);
			continue;
		}

		if (do_enter_live) {
			decoder_handle_enter_live(eng, next_title, next_artist, next_live_rate);
			continue;
		}

		if (do_seek && eng->dec.opened) {
			int was_paused = __atomic_load_n(&eng->paused, __ATOMIC_ACQUIRE);
			feeder_quiesce_and_flush(eng, false);
			double cur_sec = (double)eng->played_48k_frames / (double)AUDIO_OUT_RATE;
			double target = cur_sec + seek_delta;
			if (target < 0.0)
				target = 0.0;
			if (decoder_seek_sec(&eng->dec, target)) {
				eng->played_48k_frames = (uint64_t)(target * (double)AUDIO_OUT_RATE);
				eng->eof_reached = 0;
				biquad_reset(&eng->eq.low);
				biquad_reset(&eng->eq.mid);
				biquad_reset(&eng->eq.high);
			}
			__atomic_store_n(&eng->paused, was_paused, __ATOMIC_SEQ_CST);
			continue;
		}

			if (do_reload_art) {
				char cur_path[BROWSER_MAX_PATH];
				TrackMetadata tmp_meta;
				memset(&tmp_meta, 0, sizeof(tmp_meta));
				pthread_mutex_lock(&eng->state_mutex);
				snprintf(cur_path, sizeof(cur_path), "%s", eng->current_path);
				snprintf(tmp_meta.title, sizeof(tmp_meta.title), "%s", eng->meta.title);
				snprintf(tmp_meta.artist, sizeof(tmp_meta.artist), "%s", eng->meta.artist);
				snprintf(tmp_meta.album, sizeof(tmp_meta.album), "%s", eng->meta.album);
				snprintf(tmp_meta.genre, sizeof(tmp_meta.genre), "%s", eng->meta.genre);
				pthread_mutex_unlock(&eng->state_mutex);

				if (cur_path[0]) {
					metadata_reload_cover(&tmp_meta, cur_path);
					TrackMetadata old_meta;
					memset(&old_meta, 0, sizeof(old_meta));
					pthread_mutex_lock(&eng->state_mutex);
					if (strcmp(eng->current_path, cur_path) == 0) {
						old_meta = eng->meta;
						eng->meta = tmp_meta;
						eng->meta_generation++;
					} else {
						old_meta = tmp_meta;
					}
					pthread_mutex_unlock(&eng->state_mutex);
					metadata_free(&old_meta);
				}
				continue;
			}

			// Keep our 4-second PCM ring buffer topped up continuously from USB
		if (eng->dec.opened && !eng->dec.eof && ring_free(eng) >= 2048) {
			size_t n = decoder_read_48k(&eng->dec, eng->decode_out_buf, 2048);
			if (n > 0) {
				ring_push(eng, eng->decode_out_buf, n);
			} else {
				eng->eof_reached = 1;
			}
		} else {
			xsdk_thread_sleep(5);
		}
	}

	decoder_close(&eng->dec);
	return 0;
}

static uint32_t feeder_thread_entry(void *ctx)
{
	AudioEngine *eng = (AudioEngine *)ctx;
	float left[256];
	float right[256];

	while (eng->running) {
		float *frame = NULL;
		NTSTATUS st = xsdk_audio_next_frame(50, &frame);
		if (!NT_SUCCESS(st)) {
			if (st == STATUS_INVALID_HANDLE)
				break;
			continue;
		}

		feeder_render_256(eng, left, right);

		// Planar 6-channel 48 kHz output: Front Left & Front Right active, others silent
		memcpy(frame + XSDK_AUDIO_FRONT_LEFT * 256, left, 256 * sizeof(float));
		memcpy(frame + XSDK_AUDIO_FRONT_RIGHT * 256, right, 256 * sizeof(float));
		memset(frame + XSDK_AUDIO_CENTER * 256, 0, 256 * sizeof(float));
		memset(frame + XSDK_AUDIO_LOW_FREQUENCY * 256, 0, 256 * sizeof(float));
		memset(frame + XSDK_AUDIO_BACK_LEFT * 256, 0, 256 * sizeof(float));
		memset(frame + XSDK_AUDIO_BACK_RIGHT * 256, 0, 256 * sizeof(float));

		xsdk_audio_queue_frame();
	}
	return 0;
}
#endif

AudioEngine *audio_engine_create(void)
{
	AudioEngine *eng = (AudioEngine *)calloc(1, sizeof(AudioEngine));
	if (!eng)
		return NULL;

	eng->ring = (float *)calloc((size_t)AUDIO_RING_FRAMES * 2, sizeof(float));
	if (!eng->ring) {
		free(eng);
		return NULL;
	}
	eng->mic_ring = (float *)calloc(KARAOKE_MIC_RING_FRAMES, sizeof(float));
	eng->echo_buf = (float *)calloc(KARAOKE_ECHO_FRAMES, sizeof(float));
	// Extra phone-mic rings (v1.6.4): channels 1..3, 8192 mono floats each (~32 KB).
	// Allocation failure simply leaves those slots unusable (acquire returns -1);
	// channel 0 (legacy) is unaffected.
	for (int c = 1; c < 4; c++)
		eng->mic_chan_ring[c] = (float *)calloc(KARAOKE_MIC_RING_FRAMES, sizeof(float));
	eng->mic_chan_ring[0] = eng->mic_ring;
	// Music sync shift delay line (v1.6.4): 96512 stereo frames (~772 KB). If this
	// allocation fails the shift simply stays at 0 (direct path), playback unaffected.
	eng->music_delay = (float *)calloc((size_t)KARAOKE_MUSIC_DELAY_FRAMES * 2, sizeof(float));

	pthread_mutex_init(&eng->cmd_mutex, NULL);
	pthread_mutex_init(&eng->state_mutex, NULL);
	pthread_mutex_init(&eng->live_mutex, NULL);
	pthread_mutex_init(&eng->mic_mutex, NULL);

	eng->target_volume = 0.85f;
	eng->current_volume = 0.85f;
	eng->karaoke_enabled = 0;
	eng->karaoke_music_vol = 0.80f;
	eng->cur_k_music_vol = 1.0f;
	eng->karaoke_mic_vol = 1.00f;
	eng->cur_k_mic_vol = 1.00f;
	// Multi-mic (v1.6.4): channel 0 volume 0 = "mirror legacy karaoke_mic_vol";
	// channels 1..3 start at 100% and are adjusted independently in the panel.
	eng->mic_chan_vol[0] = 0.0f;
	for (int c = 1; c < 4; c++) {
		eng->mic_chan_vol[c] = 1.00f;
		eng->cur_k_mic_vol_chan[c] = 1.00f;
	}
	eng->cur_k_mic_vol_chan[0] = 1.00f;
	eng->karaoke_vocal_cut = 0;
	eng->karaoke_echo_level = 1; // Suave by default when mic is used
	// Accompaniment defaults (v1.6.3): visual pulse on, gentle ducking on.
	eng->karaoke_accomp = 1;
	eng->karaoke_duck = 1;
	eng->karaoke_duck_depth = 50;   // 50% -> about -6 dB at full mic level
	eng->karaoke_sensitivity = 50;  // threshold ~0.16 RMS
	eng->karaoke_duck_gain = 1.0f;
	eng->duck_gain = 1.0f;
	eng->mic_env_fast = 0.0f;
	eng->karaoke_music_shift_ms = 0; // v1.6.4: no shift by default (music glued to voice)
	eng->eq_preset = 0;
	eq_configure(&eng->eq, 0);
	spectrum_init(&eng->spectrum);
	metadata_init_default(&eng->meta, NULL);
	eng->dec.ff.fd = -1;
	return eng;
}

bool audio_engine_start(AudioEngine *eng)
{
	if (!eng)
		return false;
	eng->running = 1;

#ifndef WAVE360_HOST_TEST
	// 4 frames ahead (~21.3 ms) for snappy live Karaoke mic + rock-solid music playback
	NTSTATUS st = xsdk_audio_open(4);
	if (!NT_SUCCESS(st))
		return false;
	eng->audio_opened = true;

	// Decoder/USB + embedded cover art thread on Core 2 (HW thread 4) with 512 KB stack
	st = xsdk_thread_create_on(&eng->decoder_thread, 512 * 1024, decoder_thread_entry, eng, 4);
	if (!NT_SUCCESS(st)) {
		eng->running = 0;
		xsdk_audio_close();
		eng->audio_opened = false;
		return false;
	}

	// Audio Feeder thread on Core 1 (HW thread 2) with 128 KB stack
	st = xsdk_thread_create_on(&eng->feeder_thread, 128 * 1024, feeder_thread_entry, eng, 2);
	if (!NT_SUCCESS(st)) {
		eng->running = 0;
		NtWaitForSingleObjectEx(eng->decoder_thread, 0, 0, NULL);
		NtClose(eng->decoder_thread);
		eng->decoder_thread = 0;
		xsdk_audio_close();
		eng->audio_opened = false;
		return false;
	}
#endif
	return true;
}

void audio_engine_stop_threads(AudioEngine *eng)
{
	if (!eng || !eng->running)
		return;
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);
	eng->running = 0;

#ifndef WAVE360_HOST_TEST
	if (eng->audio_opened) {
		xsdk_audio_close();
		eng->audio_opened = false;
	}
	if (eng->feeder_thread) {
		NtWaitForSingleObjectEx(eng->feeder_thread, 0, 0, NULL);
		NtClose(eng->feeder_thread);
		eng->feeder_thread = 0;
	}
	if (eng->decoder_thread) {
		NtWaitForSingleObjectEx(eng->decoder_thread, 0, 0, NULL);
		NtClose(eng->decoder_thread);
		eng->decoder_thread = 0;
	}
#endif
}

void audio_engine_destroy(AudioEngine *eng)
{
	if (!eng)
		return;
	audio_engine_stop_threads(eng);
	decoder_close(&eng->dec);
	free(eng->cmd_mem_buf);
	eng->cmd_mem_buf = NULL;
	metadata_free(&eng->meta);
	pthread_mutex_destroy(&eng->mic_mutex);
	pthread_mutex_destroy(&eng->live_mutex);
	pthread_mutex_destroy(&eng->state_mutex);
	pthread_mutex_destroy(&eng->cmd_mutex);
	free(eng->echo_buf);
	free(eng->mic_ring);
	for (int c = 1; c < 4; c++)
		free(eng->mic_chan_ring[c]);
	free(eng->music_delay);
	free(eng->ring);
	free(eng);
}

static void clear_pending_play_cmds_locked(AudioEngine *eng)
{
	eng->cmd_play = false;
	eng->cmd_play_mem = false;
	eng->cmd_play_url = false;
	eng->cmd_enter_live = false;
	eng->cmd_seek = false;
	if (eng->cmd_mem_buf) {
		free(eng->cmd_mem_buf);
		eng->cmd_mem_buf = NULL;
		eng->cmd_mem_len = 0;
	}
}

void audio_engine_play(AudioEngine *eng, const char *path)
{
	if (!eng || !path || !path[0])
		return;
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&eng->cmd_mutex);
	clear_pending_play_cmds_locked(eng);
	snprintf(eng->cmd_path, sizeof(eng->cmd_path), "%s", path);
	eng->cmd_play = true;
	eng->cmd_stop = false;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

void audio_engine_play_memory(
	AudioEngine *eng, uint8_t *owned_buf, size_t len, AudioFormat fmt,
	const char *display_name, const char *artist_opt)
{
	if (!eng || !owned_buf || len == 0) {
		free(owned_buf);
		return;
	}
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&eng->cmd_mutex);
	clear_pending_play_cmds_locked(eng);
	eng->cmd_mem_buf = owned_buf;
	eng->cmd_mem_len = len;
	eng->cmd_mem_fmt = fmt;
	snprintf(eng->cmd_title, sizeof(eng->cmd_title), "%s", display_name ? display_name : "Áudio do Celular");
	snprintf(eng->cmd_artist, sizeof(eng->cmd_artist), "%s", artist_opt ? artist_opt : "");
	eng->cmd_play_mem = true;
	eng->cmd_stop = false;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

void audio_engine_play_url(
	AudioEngine *eng, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt)
{
	if (!eng || !url || !url[0])
		return;
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&eng->cmd_mutex);
	clear_pending_play_cmds_locked(eng);
	snprintf(eng->cmd_path, sizeof(eng->cmd_path), "%s", url);
	snprintf(eng->cmd_title, sizeof(eng->cmd_title), "%s", title_opt ? title_opt : "");
	snprintf(eng->cmd_artist, sizeof(eng->cmd_artist), "%s", artist_opt ? artist_opt : "");
	snprintf(eng->cmd_album, sizeof(eng->cmd_album), "%s", album_opt ? album_opt : "");
	eng->cmd_play_url = true;
	eng->cmd_stop = false;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

bool audio_engine_live_start(AudioEngine *eng, const char *title, const char *artist, uint32_t sample_rate)
{
	if (!eng)
		return false;
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);

#ifdef WAVE360_HOST_TEST
	decoder_handle_enter_live(eng, title, artist, sample_rate);
	return true;
#else
	pthread_mutex_lock(&eng->cmd_mutex);
	clear_pending_play_cmds_locked(eng);
	snprintf(eng->cmd_title, sizeof(eng->cmd_title), "%s", title ? title : "");
	snprintf(eng->cmd_artist, sizeof(eng->cmd_artist), "%s", artist ? artist : "");
	eng->cmd_live_rate = sample_rate ? sample_rate : AUDIO_OUT_RATE;
	eng->cmd_enter_live = true;
	eng->cmd_stop = false;
	pthread_mutex_unlock(&eng->cmd_mutex);

	for (int i = 0; i < 150; i++) {
		if (__atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) != 0)
			return true;
		xsdk_thread_sleep(2);
	}
	return __atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) != 0;
#endif
}

size_t audio_engine_live_push_s16le(AudioEngine *eng, const uint8_t *pcm_s16le, size_t stereo_frames)
{
	if (!eng || !pcm_s16le || stereo_frames == 0)
		return 0;
	if (__atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) == 0)
		return 0;

	pthread_mutex_lock(&eng->live_mutex);
	if (__atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) == 0) {
		pthread_mutex_unlock(&eng->live_mutex);
		return 0;
	}

	float tmp[1024 * 2];
	size_t pushed_src = 0;

	if (eng->live_src_rate == AUDIO_OUT_RATE) {
		while (pushed_src < stereo_frames) {
			uint32_t free_f = ring_free(eng);
			if (free_f < 256) {
#ifndef WAVE360_HOST_TEST
				pthread_mutex_unlock(&eng->live_mutex);
				xsdk_thread_sleep(4);
				pthread_mutex_lock(&eng->live_mutex);
				if (__atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) == 0)
					break;
				continue;
#else
				break;
#endif
			}
			size_t batch = stereo_frames - pushed_src;
			if (batch > 1024) batch = 1024;
			if (batch > free_f) batch = free_f;
			const uint8_t *p = pcm_s16le + pushed_src * 4;
			for (size_t i = 0; i < batch; i++) {
				int16_t sl = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
				int16_t sr = (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
				tmp[i * 2] = (float)sl * (1.0f / 32768.0f);
				tmp[i * 2 + 1] = (float)sr * (1.0f / 32768.0f);
				p += 4;
			}
			ring_push(eng, tmp, batch);
			pushed_src += batch;
		}
	} else {
		// Resample live stereo stream to 48 kHz
		size_t out_n = 0;
		while (eng->live_resample_pos < (double)stereo_frames) {
			size_t idx = (size_t)eng->live_resample_pos;
			float frac = (float)(eng->live_resample_pos - (double)idx);
			float l0, r0, l1, r1;
			const uint8_t *p1 = pcm_s16le + idx * 4;
			l1 = (float)(int16_t)((uint16_t)p1[0] | ((uint16_t)p1[1] << 8)) * (1.0f / 32768.0f);
			r1 = (float)(int16_t)((uint16_t)p1[2] | ((uint16_t)p1[3] << 8)) * (1.0f / 32768.0f);
			if (idx == 0) {
				l0 = eng->live_has_prev ? eng->live_prev_l : l1;
				r0 = eng->live_has_prev ? eng->live_prev_r : r1;
			} else {
				const uint8_t *p0 = pcm_s16le + (idx - 1) * 4;
				l0 = (float)(int16_t)((uint16_t)p0[0] | ((uint16_t)p0[1] << 8)) * (1.0f / 32768.0f);
				r0 = (float)(int16_t)((uint16_t)p0[2] | ((uint16_t)p0[3] << 8)) * (1.0f / 32768.0f);
			}
			tmp[out_n * 2] = l0 + (l1 - l0) * frac;
			tmp[out_n * 2 + 1] = r0 + (r1 - r0) * frac;
			out_n++;
			eng->live_resample_pos += eng->live_resample_step;
			if (out_n == 1024) {
				if (ring_free(eng) >= out_n)
					ring_push(eng, tmp, out_n);
				out_n = 0;
			}
		}
		if (out_n > 0 && ring_free(eng) >= out_n)
			ring_push(eng, tmp, out_n);
		const uint8_t *pl = pcm_s16le + (stereo_frames - 1) * 4;
		eng->live_prev_l = (float)(int16_t)((uint16_t)pl[0] | ((uint16_t)pl[1] << 8)) * (1.0f / 32768.0f);
		eng->live_prev_r = (float)(int16_t)((uint16_t)pl[2] | ((uint16_t)pl[3] << 8)) * (1.0f / 32768.0f);
		eng->live_has_prev = true;
		eng->live_resample_pos -= (double)stereo_frames;
		if (eng->live_resample_pos < 0.0)
			eng->live_resample_pos = 0.0;
		pushed_src = stereo_frames;
	}

	pthread_mutex_unlock(&eng->live_mutex);
	return pushed_src;
}

void audio_engine_live_stop(AudioEngine *eng)
{
	if (!eng)
		return;
	pthread_mutex_lock(&eng->live_mutex);
	if (__atomic_load_n(&eng->live_mode, __ATOMIC_ACQUIRE) != 0) {
		__atomic_store_n(&eng->live_mode, 0, __ATOMIC_SEQ_CST);
		eng->eof_reached = 1;
	}
	pthread_mutex_unlock(&eng->live_mutex);
}

void audio_engine_reload_art(AudioEngine *eng)
{
	if (!eng)
		return;
	pthread_mutex_lock(&eng->cmd_mutex);
	eng->cmd_reload_art = true;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

void audio_engine_toggle_pause(AudioEngine *eng)
{
	if (!eng)
		return;
	pthread_mutex_lock(&eng->state_mutex);
	if (eng->state == AUDIO_STATE_PLAYING) {
		__atomic_store_n(&eng->paused, 1, __ATOMIC_SEQ_CST);
		eng->state = AUDIO_STATE_PAUSED;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PAUSED, __ATOMIC_RELEASE);
	} else if (eng->state == AUDIO_STATE_PAUSED) {
		eng->state = AUDIO_STATE_PLAYING;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
	}
	pthread_mutex_unlock(&eng->state_mutex);
}

void audio_engine_set_paused(AudioEngine *eng, bool paused)
{
	if (!eng)
		return;
	pthread_mutex_lock(&eng->state_mutex);
	if (paused && eng->state == AUDIO_STATE_PLAYING) {
		__atomic_store_n(&eng->paused, 1, __ATOMIC_SEQ_CST);
		eng->state = AUDIO_STATE_PAUSED;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PAUSED, __ATOMIC_RELEASE);
	} else if (!paused && eng->state == AUDIO_STATE_PAUSED) {
		eng->state = AUDIO_STATE_PLAYING;
		__atomic_store_n(&eng->state_atomic, AUDIO_STATE_PLAYING, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->paused, 0, __ATOMIC_SEQ_CST);
	}
	pthread_mutex_unlock(&eng->state_mutex);
}

void audio_engine_stop(AudioEngine *eng)
{
	if (!eng)
		return;
	__atomic_store_n(&eng->abort_stream, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_lock(&eng->cmd_mutex);
	clear_pending_play_cmds_locked(eng);
	eng->cmd_stop = true;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

void audio_engine_seek_relative(AudioEngine *eng, double delta_sec)
{
	if (!eng)
		return;
	pthread_mutex_lock(&eng->cmd_mutex);
	eng->cmd_seek = true;
	eng->cmd_seek_delta = delta_sec;
	pthread_mutex_unlock(&eng->cmd_mutex);
}

void audio_engine_set_volume(AudioEngine *eng, float volume_0_to_1)
{
	if (!eng)
		return;
	if (volume_0_to_1 < 0.0f)
		volume_0_to_1 = 0.0f;
	if (volume_0_to_1 > 1.0f)
		volume_0_to_1 = 1.0f;
	eng->target_volume = volume_0_to_1;
}

void audio_engine_adjust_volume(AudioEngine *eng, float delta)
{
	if (!eng)
		return;
	audio_engine_set_volume(eng, eng->target_volume + delta);
}

void audio_engine_set_eq_preset(AudioEngine *eng, int preset_idx)
{
	if (!eng)
		return;
	if (preset_idx < 0 || preset_idx >= AUDIO_EQ_PRESET_COUNT)
		preset_idx = 0;
	eng->eq_preset = preset_idx;
}

void audio_engine_cycle_eq(AudioEngine *eng)
{
	if (!eng)
		return;
	eng->eq_preset = (eng->eq_preset + 1) % AUDIO_EQ_PRESET_COUNT;
}

const char *audio_karaoke_vocal_cut_label(int mode)
{
	switch (mode) {
	case 1:  return "Suave";
	case 2:  return "Forte";
	default: return "Desligado";
	}
}

const char *audio_karaoke_echo_label(int level)
{
	switch (level) {
	case 1:  return "Suave";
	case 2:  return "Médio";
	case 3:  return "Palco";
	default: return "Desligado";
	}
}

void audio_engine_karaoke_set_enabled(AudioEngine *eng, bool enabled)
{
	if (!eng) return;
	__atomic_store_n(&eng->karaoke_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_music_vol(AudioEngine *eng, float vol_0_to_1)
{
	if (!eng) return;
	if (vol_0_to_1 < 0.0f) vol_0_to_1 = 0.0f;
	if (vol_0_to_1 > 1.0f) vol_0_to_1 = 1.0f;
	eng->karaoke_music_vol = vol_0_to_1;
}

void audio_engine_karaoke_set_mic_vol(AudioEngine *eng, float vol_0_to_18)
{
	if (!eng) return;
	if (vol_0_to_18 < 0.0f) vol_0_to_18 = 0.0f;
	if (vol_0_to_18 > 1.8f) vol_0_to_18 = 1.8f;
	eng->karaoke_mic_vol = vol_0_to_18;
}

void audio_engine_karaoke_set_vocal_cut(AudioEngine *eng, int mode_0_to_2)
{
	if (!eng) return;
	if (mode_0_to_2 < 0) mode_0_to_2 = 0;
	if (mode_0_to_2 > 2) mode_0_to_2 = 2;
	__atomic_store_n(&eng->karaoke_vocal_cut, mode_0_to_2, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_echo(AudioEngine *eng, int level_0_to_3)
{
	if (!eng) return;
	if (level_0_to_3 < 0) level_0_to_3 = 0;
	if (level_0_to_3 > 3) level_0_to_3 = 3;
	__atomic_store_n(&eng->karaoke_echo_level, level_0_to_3, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_accomp(AudioEngine *eng, bool enabled)
{
	if (!eng) return;
	__atomic_store_n(&eng->karaoke_accomp, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_duck(AudioEngine *eng, bool enabled)
{
	if (!eng) return;
	__atomic_store_n(&eng->karaoke_duck, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_duck_depth(AudioEngine *eng, int pct_0_to_100)
{
	if (!eng) return;
	if (pct_0_to_100 < 0) pct_0_to_100 = 0;
	if (pct_0_to_100 > 100) pct_0_to_100 = 100;
	__atomic_store_n(&eng->karaoke_duck_depth, pct_0_to_100, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_sensitivity(AudioEngine *eng, int pct_0_to_100)
{
	if (!eng) return;
	if (pct_0_to_100 < 0) pct_0_to_100 = 0;
	if (pct_0_to_100 > 100) pct_0_to_100 = 100;
	__atomic_store_n(&eng->karaoke_sensitivity, pct_0_to_100, __ATOMIC_RELEASE);
}

void audio_engine_karaoke_set_music_shift(AudioEngine *eng, int ms_m2000_p2000)
{
	if (!eng) return;
	if (ms_m2000_p2000 < -KARAOKE_MUSIC_DELAY_MAX_MS) ms_m2000_p2000 = -KARAOKE_MUSIC_DELAY_MAX_MS;
	if (ms_m2000_p2000 > KARAOKE_MUSIC_DELAY_MAX_MS) ms_m2000_p2000 = KARAOKE_MUSIC_DELAY_MAX_MS;
	__atomic_store_n(&eng->karaoke_music_shift_ms, ms_m2000_p2000, __ATOMIC_RELEASE);
}

// Multi-mic channel helpers (v1.6.4). Channel 0 reuses the legacy ring/counters
// so single-phone behavior is byte-for-byte the pre-v1.6.4 path.
static inline uint32_t mic_chan_used(const AudioEngine *eng, int c)
{
	uint32_t w = __atomic_load_n(&eng->mic_chan_write[c], __ATOMIC_ACQUIRE);
	uint32_t r = __atomic_load_n(&eng->mic_chan_read[c], __ATOMIC_ACQUIRE);
	return w - r;
}

static inline uint32_t mic_chan_free(const AudioEngine *eng, int c)
{
	uint32_t u = mic_chan_used(eng, c);
	return (u >= KARAOKE_MIC_RING_FRAMES) ? 0u : (KARAOKE_MIC_RING_FRAMES - u);
}

static void mic_chan_push_ring(AudioEngine *eng, int c, const float *mono, size_t frames)
{
	uint32_t w = __atomic_load_n(&eng->mic_chan_write[c], __ATOMIC_RELAXED);
	for (size_t i = 0; i < frames; i++) {
		eng->mic_chan_ring[c][w & KARAOKE_MIC_RING_MASK] = mono[i];
		w++;
	}
	__atomic_store_n(&eng->mic_chan_write[c], w, __ATOMIC_RELEASE);
}

size_t audio_engine_karaoke_push_mic_s16le_chan(
	AudioEngine *eng, int chan, const uint8_t *mono_s16le, size_t samples, uint32_t sample_rate)
{
	if (!eng || chan < 0 || chan > 3 || !mono_s16le || samples == 0)
		return 0;
	float *ring = (chan == 0) ? eng->mic_ring : eng->mic_chan_ring[chan];
	if (!ring)
		return 0;
	if (sample_rate < 8000 || sample_rate > 96000)
		sample_rate = 24000;

	if (chan == 0) {
		// v1.6.5 fix: channel 0 is the proven v1.6.3 single-phone path, byte
		// for byte. The v1.6.4 generalized push wrote samples into the legacy
		// ring but advanced only mic_chan_write[0], while the feeder reads
		// the legacy mic_write counter — so mic_avail stayed 0, the jitter
		// buffer never primed and the phone mic was silent on TV. Legacy
		// counters here; the mic_chan_* mirrors below are panel-only.
		pthread_mutex_lock(&eng->mic_mutex);
		__atomic_store_n(&eng->mic_stop_req, 0, __ATOMIC_RELEASE);
		if (eng->mic_src_rate != sample_rate) {
			eng->mic_src_rate = sample_rate;
			eng->mic_resample_step = (double)sample_rate / (double)AUDIO_OUT_RATE;
			eng->mic_resample_pos = 0.0;
			eng->mic_has_prev = false;
		}
		float tmp[1024];
		size_t pushed_out = 0;
		if (sample_rate == AUDIO_OUT_RATE) {
			size_t pos = 0;
			while (pos < samples) {
				uint32_t free_f = mic_ring_free(eng);
				if (free_f < 64) break;
				size_t batch = samples - pos;
				if (batch > 1024) batch = 1024;
				if (batch > free_f) batch = free_f;
				const uint8_t *p = mono_s16le + pos * 2;
				for (size_t i = 0; i < batch; i++) {
					int16_t s = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
					tmp[i] = (float)s * (1.0f / 32768.0f);
					p += 2;
				}
				mic_ring_push(eng, tmp, batch);
				pos += batch;
				pushed_out += batch;
			}
		} else {
			size_t out_n = 0;
			while (eng->mic_resample_pos < (double)samples) {
				size_t idx = (size_t)eng->mic_resample_pos;
				float frac = (float)(eng->mic_resample_pos - (double)idx);
				const uint8_t *p1 = mono_s16le + idx * 2;
				float s1 = (float)(int16_t)((uint16_t)p1[0] | ((uint16_t)p1[1] << 8)) * (1.0f / 32768.0f);
				float s0;
				if (idx == 0) {
					s0 = eng->mic_has_prev ? eng->mic_prev_s : s1;
				} else {
					const uint8_t *p0 = mono_s16le + (idx - 1) * 2;
					s0 = (float)(int16_t)((uint16_t)p0[0] | ((uint16_t)p0[1] << 8)) * (1.0f / 32768.0f);
				}
				tmp[out_n++] = s0 + (s1 - s0) * frac;
				eng->mic_resample_pos += eng->mic_resample_step;
				if (out_n == 1024) {
					if (mic_ring_free(eng) >= out_n) {
						mic_ring_push(eng, tmp, out_n);
						pushed_out += out_n;
					}
					out_n = 0;
				}
			}
			if (out_n > 0 && mic_ring_free(eng) >= out_n) {
				mic_ring_push(eng, tmp, out_n);
				pushed_out += out_n;
			}
			const uint8_t *pl = mono_s16le + (samples - 1) * 2;
			eng->mic_prev_s = (float)(int16_t)((uint16_t)pl[0] | ((uint16_t)pl[1] << 8)) * (1.0f / 32768.0f);
			eng->mic_has_prev = true;
			eng->mic_resample_pos -= (double)samples;
			if (eng->mic_resample_pos < 0.0)
				eng->mic_resample_pos = 0.0;
		}
		__atomic_store_n(&eng->mic_idle_frames, 0, __ATOMIC_RELAXED);
		__atomic_add_fetch(&eng->mic_rx_pkts, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&eng->mic_active, 1, __ATOMIC_RELEASE);
		// Panel mirrors for channel 0 (status JSON / VU meter). Fresh loads
		// only: these counters never drive the feeder, so they cannot
		// desync the single-phone path again.
		__atomic_store_n(&eng->mic_chan_stop_req[0], 0, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_chan_idle[0], 0, __ATOMIC_RELAXED);
		__atomic_add_fetch(&eng->mic_chan_pkts[0], 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&eng->mic_chan_active[0], 1, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_chan_write[0],
			__atomic_load_n(&eng->mic_write, __ATOMIC_ACQUIRE), __ATOMIC_RELAXED);
		__atomic_store_n(&eng->mic_chan_read[0],
			__atomic_load_n(&eng->mic_read, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
		pthread_mutex_unlock(&eng->mic_mutex);
		return pushed_out;
	}

	pthread_mutex_lock(&eng->mic_mutex);
	__atomic_store_n(&eng->mic_chan_stop_req[chan], 0, __ATOMIC_RELEASE);
	if (chan == 0)
		__atomic_store_n(&eng->mic_stop_req, 0, __ATOMIC_RELEASE);
	if (eng->mic_chan_src_rate[chan] != sample_rate) {
		eng->mic_chan_src_rate[chan] = sample_rate;
		eng->mic_chan_resample_step[chan] = (double)sample_rate / (double)AUDIO_OUT_RATE;
		eng->mic_chan_resample_pos[chan] = 0.0;
		eng->mic_chan_has_prev[chan] = false;
	}
	if (chan == 0) { // keep legacy mirrors in sync for the single-mic path
		eng->mic_src_rate = eng->mic_chan_src_rate[0];
		eng->mic_resample_step = eng->mic_chan_resample_step[0];
		eng->mic_resample_pos = eng->mic_chan_resample_pos[0];
		eng->mic_has_prev = eng->mic_chan_has_prev[0];
		eng->mic_prev_s = eng->mic_chan_prev_s[0];
	}

	float tmp[1024];
	size_t pushed_out = 0;
	if (sample_rate == AUDIO_OUT_RATE) {
		size_t pos = 0;
		while (pos < samples) {
			uint32_t free_f = mic_chan_free(eng, chan);
			if (free_f < 64) break;
			size_t batch = samples - pos;
			if (batch > 1024) batch = 1024;
			if (batch > free_f) batch = free_f;
			const uint8_t *p = mono_s16le + pos * 2;
			for (size_t i = 0; i < batch; i++) {
				int16_t s = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
				tmp[i] = (float)s * (1.0f / 32768.0f);
				p += 2;
			}
			mic_chan_push_ring(eng, chan, tmp, batch);
			pos += batch;
			pushed_out += batch;
		}
	} else {
		size_t out_n = 0;
		while (eng->mic_chan_resample_pos[chan] < (double)samples) {
			size_t idx = (size_t)eng->mic_chan_resample_pos[chan];
			float frac = (float)(eng->mic_chan_resample_pos[chan] - (double)idx);
			const uint8_t *p1 = mono_s16le + idx * 2;
			float s1 = (float)(int16_t)((uint16_t)p1[0] | ((uint16_t)p1[1] << 8)) * (1.0f / 32768.0f);
			float s0;
			if (idx == 0) {
				s0 = eng->mic_chan_has_prev[chan] ? eng->mic_chan_prev_s[chan] : s1;
			} else {
				const uint8_t *p0 = mono_s16le + (idx - 1) * 2;
				s0 = (float)(int16_t)((uint16_t)p0[0] | ((uint16_t)p0[1] << 8)) * (1.0f / 32768.0f);
			}
			tmp[out_n++] = s0 + (s1 - s0) * frac;
			eng->mic_chan_resample_pos[chan] += eng->mic_chan_resample_step[chan];
			if (out_n == 1024) {
				if (mic_chan_free(eng, chan) >= out_n) {
					mic_chan_push_ring(eng, chan, tmp, out_n);
					pushed_out += out_n;
				}
				out_n = 0;
			}
		}
		if (out_n > 0 && mic_chan_free(eng, chan) >= out_n) {
			mic_chan_push_ring(eng, chan, tmp, out_n);
			pushed_out += out_n;
		}
		const uint8_t *pl = mono_s16le + (samples - 1) * 2;
		eng->mic_chan_prev_s[chan] = (float)(int16_t)((uint16_t)pl[0] | ((uint16_t)pl[1] << 8)) * (1.0f / 32768.0f);
		eng->mic_chan_has_prev[chan] = true;
		eng->mic_chan_resample_pos[chan] -= (double)samples;
		if (eng->mic_chan_resample_pos[chan] < 0.0)
			eng->mic_chan_resample_pos[chan] = 0.0;
	}

	__atomic_store_n(&eng->mic_chan_idle[chan], 0, __ATOMIC_RELAXED);
	__atomic_add_fetch(&eng->mic_chan_pkts[chan], 1u, __ATOMIC_RELAXED);
	__atomic_store_n(&eng->mic_chan_active[chan], 1, __ATOMIC_RELEASE);
	if (chan == 0) {
		eng->mic_resample_pos = eng->mic_chan_resample_pos[0];
		eng->mic_has_prev = eng->mic_chan_has_prev[0];
		eng->mic_prev_s = eng->mic_chan_prev_s[0];
		__atomic_store_n(&eng->mic_idle_frames, 0, __ATOMIC_RELAXED);
		__atomic_add_fetch(&eng->mic_rx_pkts, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&eng->mic_active, 1, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&eng->mic_mutex);
	return pushed_out;
}

size_t audio_engine_karaoke_push_mic_s16le(
	AudioEngine *eng, const uint8_t *mono_s16le, size_t samples, uint32_t sample_rate)
{
	return audio_engine_karaoke_push_mic_s16le_chan(eng, 0, mono_s16le, samples, sample_rate);
}

int audio_engine_karaoke_mic_acquire(AudioEngine *eng)
{
	if (!eng) return -1;
	pthread_mutex_lock(&eng->mic_mutex);
	for (int c = 0; c < 4; c++) {
		if (!eng->mic_chan_ring[c])
			continue;
		if (__atomic_load_n(&eng->mic_chan_used[c], __ATOMIC_ACQUIRE) == 0) {
			__atomic_store_n(&eng->mic_chan_used[c], 1, __ATOMIC_RELEASE);
			pthread_mutex_unlock(&eng->mic_mutex);
			return c;
		}
	}
	pthread_mutex_unlock(&eng->mic_mutex);
	return -1;
}

bool audio_engine_karaoke_mic_reserve_chan(AudioEngine *eng, int chan)
{
	if (!eng || chan < 0 || chan > 3) return false;
	if (!eng->mic_chan_ring[chan]) return false;
	pthread_mutex_lock(&eng->mic_mutex);
	// A new owner is taking this slot: clear any dying thread's stop request
	// so the feeder does not drain the fresh connection, then mark it used.
	__atomic_store_n(&eng->mic_chan_used[chan], 1, __ATOMIC_RELEASE);
	__atomic_store_n(&eng->mic_chan_stop_req[chan], 0, __ATOMIC_RELEASE);
	__atomic_store_n(&eng->mic_chan_active[chan], 0, __ATOMIC_RELEASE);
	if (chan == 0) {
		__atomic_store_n(&eng->mic_stop_req, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_active, 0, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&eng->mic_mutex);
	return true;
}

void audio_engine_karaoke_mic_release(AudioEngine *eng, int chan)
{
	if (!eng || chan < 0 || chan > 3) return;
	pthread_mutex_lock(&eng->mic_mutex);
	__atomic_store_n(&eng->mic_chan_active[chan], 0, __ATOMIC_RELEASE);
	__atomic_store_n(&eng->mic_chan_stop_req[chan], 1, __ATOMIC_RELEASE);
	if (chan == 0) {
		__atomic_store_n(&eng->mic_active, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_stop_req, 1, __ATOMIC_RELEASE);
	}
	eng->mic_chan_has_prev[chan] = false;
	eng->mic_chan_resample_pos[chan] = 0.0;
	eng->mic_chan_src_rate[chan] = 0;
	eng->mic_chan_pkts[chan] = 0;
	if (chan == 0) {
		eng->mic_has_prev = false;
		eng->mic_resample_pos = 0.0;
		eng->mic_src_rate = 0;
	}
	__atomic_store_n(&eng->mic_chan_used[chan], 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&eng->mic_mutex);
}

void audio_engine_karaoke_set_mic_chan_vol(AudioEngine *eng, int chan, float vol_0_to_18)
{
	if (!eng || chan < 0 || chan > 3) return;
	if (vol_0_to_18 < 0.0f) vol_0_to_18 = 0.0f;
	if (vol_0_to_18 > 1.8f) vol_0_to_18 = 1.8f;
	eng->mic_chan_vol[chan] = vol_0_to_18; // plain volatile float store
}

void audio_engine_karaoke_mic_stop_chan(AudioEngine *eng, int chan)
{
	if (!eng || chan < 0 || chan > 3) return;
	pthread_mutex_lock(&eng->mic_mutex);
	__atomic_store_n(&eng->mic_chan_active[chan], 0, __ATOMIC_RELEASE);
	__atomic_store_n(&eng->mic_chan_stop_req[chan], 1, __ATOMIC_RELEASE);
	if (chan == 0) {
		__atomic_store_n(&eng->mic_active, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&eng->mic_stop_req, 1, __ATOMIC_RELEASE);
	}
	eng->mic_chan_has_prev[chan] = false;
	eng->mic_chan_resample_pos[chan] = 0.0;
	if (chan == 0) {
		eng->mic_has_prev = false;
		eng->mic_resample_pos = 0.0;
	}
	pthread_mutex_unlock(&eng->mic_mutex);
}

void audio_engine_karaoke_mic_stop(AudioEngine *eng)
{
	audio_engine_karaoke_mic_stop_chan(eng, 0);
}

void audio_engine_get_snapshot(AudioEngine *eng, AudioSnapshot *out)
{
	if (!eng || !out)
		return;
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&eng->state_mutex);
	out->state = eng->state;
	out->format = eng->format;
	out->sample_rate = eng->sample_rate;
	out->channels = eng->channels;
	out->position_sec = (double)eng->played_48k_frames / (double)AUDIO_OUT_RATE;
	out->duration_sec = (double)eng->total_48k_frames / (double)AUDIO_OUT_RATE;
	if (out->duration_sec > 0.0 && out->position_sec > out->duration_sec)
		out->duration_sec = out->position_sec;
	out->volume = eng->target_volume;
	out->eq_preset = eng->eq_preset;
	out->buffer_fill_pct = (int)((uint64_t)ring_used(eng) * 100u / (AUDIO_RING_FRAMES - 1));
	out->track_finished_seq = eng->track_finished_seq;
	out->meta_generation = eng->meta_generation;
	snprintf(out->current_path, sizeof(out->current_path), "%s", eng->current_path);
	snprintf(out->error_msg, sizeof(out->error_msg), "%s", eng->error_msg);
	out->is_live_stream = eng->is_live_stream;
	snprintf(out->source_label, sizeof(out->source_label), "%s", eng->source_label);
	snprintf(out->title, sizeof(out->title), "%s", eng->meta.title);
	snprintf(out->artist, sizeof(out->artist), "%s", eng->meta.artist);
	snprintf(out->album, sizeof(out->album), "%s", eng->meta.album);
	snprintf(out->genre, sizeof(out->genre), "%s", eng->meta.genre);
	out->has_art = eng->meta.has_art;
	out->accent_r = eng->meta.accent_r;
	out->accent_g = eng->meta.accent_g;
	out->accent_b = eng->meta.accent_b;
	memcpy(out->spectrum, eng->spectrum.bands, sizeof(out->spectrum));
	memcpy(out->peaks, eng->spectrum.peaks, sizeof(out->peaks));
	out->bass_energy = eng->spectrum.bass;
	out->mid_energy = eng->spectrum.mid;
	out->karaoke_enabled = (__atomic_load_n(&eng->karaoke_enabled, __ATOMIC_ACQUIRE) != 0);
	out->mic_active = (__atomic_load_n(&eng->mic_active, __ATOMIC_ACQUIRE) != 0);
	out->mic_level = eng->mic_rms_level;
	out->mic_rx_pkts = __atomic_load_n(&eng->mic_rx_pkts, __ATOMIC_RELAXED);
	out->karaoke_music_vol = eng->karaoke_music_vol;
	out->karaoke_mic_vol = eng->karaoke_mic_vol;
	out->karaoke_vocal_cut = __atomic_load_n(&eng->karaoke_vocal_cut, __ATOMIC_ACQUIRE);
	out->karaoke_echo_level = __atomic_load_n(&eng->karaoke_echo_level, __ATOMIC_ACQUIRE);
	out->karaoke_accomp = (__atomic_load_n(&eng->karaoke_accomp, __ATOMIC_ACQUIRE) != 0);
	out->karaoke_duck = (__atomic_load_n(&eng->karaoke_duck, __ATOMIC_ACQUIRE) != 0);
	out->karaoke_duck_depth = __atomic_load_n(&eng->karaoke_duck_depth, __ATOMIC_ACQUIRE);
	out->karaoke_sensitivity = __atomic_load_n(&eng->karaoke_sensitivity, __ATOMIC_ACQUIRE);
	out->karaoke_duck_gain = eng->karaoke_duck_gain;
	out->karaoke_music_shift_ms = __atomic_load_n(&eng->karaoke_music_shift_ms, __ATOMIC_ACQUIRE);
	for (int c = 0; c < 4; c++) {
		out->mic_chan_active[c] = (__atomic_load_n(&eng->mic_chan_active[c], __ATOMIC_ACQUIRE) != 0);
		out->mic_chan_level[c] = eng->mic_chan_level[c];
		out->mic_chan_pkts[c] = __atomic_load_n(&eng->mic_chan_pkts[c], __ATOMIC_RELAXED);
		float cv = eng->mic_chan_vol[c];
		out->mic_chan_vol[c] = (c == 0 && cv <= 0.001f) ? eng->karaoke_mic_vol : cv;
	}
	pthread_mutex_unlock(&eng->state_mutex);
}

bool audio_engine_copy_art(AudioEngine *eng, uint32_t *dst_256x256, uint32_t *out_generation)
{
	if (!eng || !dst_256x256)
		return false;
	bool copied = false;
	pthread_mutex_lock(&eng->state_mutex);
	if (out_generation)
		*out_generation = eng->meta_generation;
	if (eng->meta.has_art && eng->meta.art_argb) {
		memcpy(dst_256x256, eng->meta.art_argb, (size_t)META_ART_SIZE * META_ART_SIZE * sizeof(uint32_t));
		copied = true;
	}
	pthread_mutex_unlock(&eng->state_mutex);
	return copied;
}

#ifdef WAVE360_HOST_TEST
bool audio_engine_host_open_sync(AudioEngine *eng, const char *path)
{
	decoder_handle_open(eng, path);
	return eng->state == AUDIO_STATE_PLAYING;
}

bool audio_engine_host_open_memory_sync(
	AudioEngine *eng, uint8_t *owned_buf, size_t len, AudioFormat fmt,
	const char *display_name, const char *artist_opt)
{
	decoder_handle_open_memory(eng, owned_buf, len, fmt, display_name, artist_opt);
	return eng->state == AUDIO_STATE_PLAYING;
}

bool audio_engine_host_open_url_sync(
	AudioEngine *eng, const char *url,
	const char *title_opt, const char *artist_opt, const char *album_opt)
{
	decoder_handle_open_url(eng, url, title_opt, artist_opt, album_opt);
	return eng->state == AUDIO_STATE_PLAYING;
}

size_t audio_engine_host_decode_step(AudioEngine *eng)
{
	if (!eng->dec.opened || eng->dec.eof || ring_free(eng) < 2048)
		return 0;
	size_t n = decoder_read_48k(&eng->dec, eng->decode_out_buf, 2048);
	if (n > 0)
		ring_push(eng, eng->decode_out_buf, n);
	else
		eng->eof_reached = 1;
	return n;
}

size_t audio_engine_host_pull_frame(AudioEngine *eng, float out_left[256], float out_right[256])
{
	return feeder_render_256(eng, out_left, out_right);
}
#endif
