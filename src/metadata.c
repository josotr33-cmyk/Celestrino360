#include "metadata.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STBI_NO_SIMD
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb_image.h"

enum {
	MAX_ART_BLOB_BYTES = 10 * 1024 * 1024,
	MAX_ID3_SCAN_BYTES = 12 * 1024 * 1024,
	READ_CHUNK_BYTES = 65536,
	FATX_SAFE_STEM_MAX = 36,
};

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t read_be24(const uint8_t *p)
{
	return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

static uint32_t read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t read_syncsafe32(const uint8_t *p)
{
	return (((uint32_t)p[0] & 0x7Fu) << 21) | (((uint32_t)p[1] & 0x7Fu) << 14) |
	       (((uint32_t)p[2] & 0x7Fu) << 7) | ((uint32_t)p[3] & 0x7Fu);
}

static void trim_spaces(char *s)
{
	if (!s)
		return;
	char *start = s;
	while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
		start++;
	if (start != s)
		memmove(s, start, strlen(start) + 1);
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
		s[--n] = '\0';
	}
}

static const char *id3v1_genre_name(int idx)
{
	static const char *const genres[] = {
		"Blues", "Rock Clássico", "Country", "Dance", "Disco", "Funk", "Grunge", "Hip-Hop",
		"Jazz", "Metal", "New Age", "Flashback", "Outro", "Pop", "R&B", "Rap",
		"Reggae", "Rock", "Techno", "Industrial", "Alternativo", "Ska", "Death Metal", "Pranks",
		"Trilha Sonora", "Euro-Techno", "Ambiente", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion", "Trance",
		"Clássica", "Instrumental", "Acid", "House", "Game", "Sound Clip", "Gospel", "Noise",
		"Rock Alternativo", "Bass", "Soul", "Punk", "Space", "Meditação", "Pop Instrumental", "Rock Instrumental",
		"Étnica", "Gótico", "Darkwave", "Techno-Industrial", "Eletrônica", "Pop-Folk", "Eurodance", "Dream",
		"Southern Rock", "Comédia", "Cult", "Gangsta", "Top 40", "Rap Cristão", "Pop/Funk", "Jungle",
		"Nativa", "Cabaret", "New Wave", "Psicodélico", "Rave", "Showtunes", "Trailer", "Lo-Fi",
		"Tribal", "Acid Punk", "Acid Jazz", "Polka", "Retrô", "Musical", "Rock & Roll", "Hard Rock",
		"Folk", "Folk-Rock", "Nacional", "Swing", "Fast Fusion", "Bebop", "Latina", "Revival",
		"Celta", "Bluegrass", "Avantgarde", "Gothic Rock", "Rock Progressivo", "Rock Psicodélico", "Rock Sinfônico", "Slow Rock",
		"Big Band", "Coral", "Easy Listening", "Acústico", "Humor", "Discurso", "Chanson", "Ópera",
		"Música de Câmara", "Sonata", "Sinfonia", "Booty Bass", "Primus", "Porn Groove", "Sátira", "Slow Jam",
		"Club", "Tango", "Samba", "Folclore", "Balada", "Power Ballad", "Rhythmic Soul", "Freestyle",
		"Dueto", "Punk Rock", "Drum Solo", "A Cappella", "Euro-House", "Dance Hall", "Goa", "Drum & Bass",
		"Club-House", "Hardcore", "Terror", "Indie", "BritPop", "Afro-Punk", "Polsk Punk", "Beat",
		"Christian Gangsta", "Heavy Metal", "Black Metal", "Crossover", "Cristã Contemporânea", "Rock Cristão", "Merengue", "Salsa",
		"Thrash Metal", "Anime", "J-Pop", "Synthpop",
	};
	if (idx < 0 || idx >= (int)(sizeof(genres) / sizeof(genres[0])))
		return NULL;
	return genres[idx];
}


// --- Ritmos canonicalization (v1.6.4) ---------------------------------------
// Downloaded MP3s carry free-form genre tags ("Sertanejo Universitario",
// "MPB/Pop", "Electronic/Dance", "Funk Carioca", ...). Copying them verbatim
// fragments the Ritmos tab into near-duplicate groups and piles ~1000 tracks
// under one bucket. Instead fold accents/case and map every known synonym or
// variant onto a short readable list. Empty/generic tags yield no genre so
// callers can fall back to the folder name; unknown short words are kept.
static char fold_cp(uint32_t cp)
{
	if ((cp >= 'A' && cp <= 'Z')) return (char)(cp + 32);
	if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) return (char)cp;
	switch (cp) {
	case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
	case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
	case 0xC6: case 0xE6: return 'a';
	case 0xC7: case 0xE7: return 'c';
	case 0xC8: case 0xC9: case 0xCA: case 0xCB:
	case 0xE8: case 0xE9: case 0xEA: case 0xEB: return 'e';
	case 0xCC: case 0xCD: case 0xCE: case 0xCF:
	case 0xEC: case 0xED: case 0xEE: case 0xEF: return 'i';
	case 0xD1: case 0xF1: return 'n';
	case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6:
	case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6:
	case 0xD8: case 0xF8: return 'o';
	case 0xD9: case 0xDA: case 0xDB: case 0xDC:
	case 0xF9: case 0xFA: case 0xFB: case 0xFC: return 'u';
	case 0xDD: case 0xFD: case 0xFF: return 'y';
	case 0xDE: case 0xFE: return 'p';
	case 0xDF: return 's';
	case 0xD0: case 0xF0: return 'd';
	default: return 0;
	}
}

// Accent/case-folded copy: folded letters/digits kept, everything else
// (punctuation, separators, undecodable bytes) collapses to single spaces.
static void fold_text(const char *src, char *dst, size_t cap)
{
	if (!dst || cap < 2) return;
	size_t o = 0;
	bool last_space = true;
	for (size_t i = 0; src && src[i] && o + 1 < cap;) {
		unsigned char c = (unsigned char)src[i];
		char f;
		if (c < 0x80) {
			f = fold_cp(c);
			i += 1;
		} else if (c >= 0xC2 && (unsigned char)src[i + 1] >= 0x80 &&
			   ((unsigned char)src[i + 1] & 0xC0u) == 0x80u) {
			uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6) |
				      (uint32_t)((unsigned char)src[i + 1] & 0x3Fu);
			f = fold_cp(cp);
			i += 2;
		} else {
			f = fold_cp(c); // raw Latin-1 byte
			i += 1;
		}
		if (f == 0) {
			if (last_space) continue;
			last_space = true;
			dst[o++] = ' ';
		} else {
			last_space = false;
			dst[o++] = f;
		}
	}
	while (o > 0 && dst[o - 1] == ' ') o--;
	dst[o] = '\0';
}

// Whole-word search in folded text ("pop" must not match inside "popular").
static bool folded_contains_word(const char *folded, const char *word)
{
	if (!folded || !word || !word[0]) return false;
	size_t wl = strlen(word);
	for (const char *p = folded; *p; p++) {
		if (strncmp(p, word, wl) != 0) continue;
		bool left_ok = (p == folded) || (p[-1] == ' ');
		bool right_ok = (p[wl] == '\0') || (p[wl] == ' ');
		if (left_ok && right_ok) return true;
	}
	return false;
}

typedef struct { const char *kw; const char *label; } GenreRule;

// Ordered most-specific first; keywords are ASCII and matched against the
// folded tag as whole words. Keep this list short and readable on TV.
static const GenreRule kGenreRules[] = {
	{ "sertanejo universitario", "Sertanejo" }, { "sertanejo", "Sertanejo" },
	{ "modao", "Sertanejo" }, { "moda de viola", "Sertanejo" }, { "caipira", "Sertanejo" },
	{ "sertanejo folk", "Sertanejo" },
	{ "piseiro", "Piseiro" }, { "pisadinha", "Piseiro" },
	{ "forro", "Forró" }, { "xote", "Forró" }, { "baiao", "Forró" },
	{ "xaxado", "Forró" }, { "arrasta pe", "Forró" },
	{ "arrocha", "Arrocha" }, { "sofrencia", "Arrocha" },
	{ "brega", "Brega" }, { "calypso", "Brega" },
	{ "jazz funk", "Disco" }, { "funk americano", "Disco" },
	{ "funk carioca", "Funk" }, { "funk brasileiro", "Funk" }, { "funk", "Funk" },
	{ "pagode", "Pagode" },
	{ "samba enredo", "Samba" }, { "samba", "Samba" },
	{ "musica popular brasileira", "MPB" }, { "mpb", "MPB" },
	{ "axe", "Axé" },
	{ "gospel", "Gospel" }, { "louvor", "Gospel" }, { "adoracao", "Gospel" },
	{ "crista", "Gospel" }, { "cristao", "Gospel" }, { "christian", "Gospel" },
	{ "trap", "Trap" }, { "drill", "Trap" },
	{ "hip hop brasileiro", "Hip-Hop" }, { "hip hop", "Hip-Hop" }, { "hiphop", "Hip-Hop" },
	{ "rap nacional", "Rap" }, { "rap", "Rap" },
	{ "rhythm and blues", "R&B" }, { "r b", "R&B" }, { "rnb", "R&B" },
	{ "black music", "Soul" }, { "motown", "Soul" }, { "soul", "Soul" },
	{ "eletronica", "Eletrônica" }, { "electronic", "Eletrônica" },
	{ "edm", "Eletrônica" }, { "house", "Eletrônica" }, { "techno", "Eletrônica" },
	{ "trance", "Eletrônica" }, { "dance", "Eletrônica" }, { "dubstep", "Eletrônica" },
	{ "drum and bass", "Eletrônica" }, { "drum n bass", "Eletrônica" }, { "dnb", "Eletrônica" },
	{ "eurodance", "Eletrônica" }, { "club", "Eletrônica" }, { "rave", "Eletrônica" },
	{ "lofi", "Lo-Fi" }, { "lo fi", "Lo-Fi" },
	{ "kpop", "K-Pop" }, { "k pop", "K-Pop" }, { "jpop", "K-Pop" }, { "j pop", "K-Pop" },
	{ "reggaeton", "Reggaeton" }, { "perreo", "Reggaeton" }, { "dembow", "Reggaeton" },
	{ "reggae", "Reggae" }, { "dancehall", "Reggae" }, { "ragga", "Reggae" }, { "ska", "Reggae" },
	{ "heavy metal", "Metal" }, { "black metal", "Metal" }, { "death metal", "Metal" },
	{ "thrash metal", "Metal" }, { "power metal", "Metal" }, { "metal", "Metal" },
	{ "punk", "Punk" }, { "hardcore", "Punk" },
	{ "pop rock", "Pop" },
	{ "rock progressivo", "Rock" }, { "rock psicodelico", "Rock" },
	{ "rock sinfonico", "Rock" }, { "rock alternativo", "Rock" },
	{ "hard rock", "Rock" }, { "rock and roll", "Rock" }, { "rock roll", "Rock" },
	{ "rock", "Rock" }, { "grunge", "Rock" }, { "britpop", "Rock" },
	{ "new wave", "Rock" }, { "indie", "Rock" }, { "alternativo", "Rock" },
	{ "pop", "Pop" }, { "top 40", "Pop" }, { "teen pop", "Pop" },
	{ "flashback", "Flashback" }, { "anos 80", "Flashback" }, { "anos 90", "Flashback" },
	{ "anos 70", "Flashback" }, { "anos 60", "Flashback" }, { "retro", "Flashback" },
	{ "oldies", "Flashback" },
	{ "latina", "Latina" }, { "latin", "Latina" }, { "salsa", "Latina" },
	{ "merengue", "Latina" }, { "bachata", "Latina" }, { "mambo", "Latina" },
	{ "bolero", "Latina" }, { "tango", "Latina" },
	{ "acid jazz", "Jazz" }, { "big band", "Jazz" }, { "bebop", "Jazz" },
	{ "swing", "Jazz" }, { "fusion", "Jazz" }, { "jazz", "Jazz" },
	{ "blues", "Blues" },
	{ "musica de camara", "Clássica" }, { "classica", "Clássica" },
	{ "classical", "Clássica" }, { "erudita", "Clássica" }, { "orquestra", "Clássica" },
	{ "sinfonica", "Clássica" }, { "sinfonia", "Clássica" }, { "sonata", "Clássica" },
	{ "opera", "Clássica" }, { "coral", "Clássica" },
	{ "bluegrass", "Country" }, { "country", "Country" }, { "folk", "Country" },
	{ "disco", "Disco" },
	{ "anime", "Anime" }, { "geek", "Anime" }, { "otaku", "Anime" },
	{ "game", "Games" }, { "games", "Games" },
	{ "trilha sonora", "Trilha Sonora" }, { "soundtrack", "Trilha Sonora" }, { "ost", "Trilha Sonora" },
	{ "infantil", "Infantil" }, { "kids", "Infantil" }, { "children", "Infantil" },
	{ "criancas", "Infantil" },
	{ "instrumental", "Instrumental" },
	{ "acustico", "Acústico" }, { "acustica", "Acústico" }, { "unplugged", "Acústico" },
	{ "romanticas", "Românticas" }, { "romantica", "Românticas" }, { "romantic", "Românticas" },
	{ "balada", "Românticas" }, { "slow jam", "Românticas" }, { "love songs", "Românticas" },
	{ "treino", "Treino" }, { "academia", "Treino" }, { "workout", "Treino" }, { "fitness", "Treino" },
	{ "meditacao", "Meditação" }, { "new age", "Meditação" }, { "ambient", "Meditação" },
	{ "ambiente", "Meditação" }, { "relax", "Meditação" },
	{ "comedia", "Comédia" }, { "humor", "Comédia" },
	{ "nacional", "MPB" }, { "brasil", "MPB" }, { "brazilian", "MPB" },
};

static const char *canonical_genre_label(const char *folded)
{
	if (!folded || !folded[0]) return NULL;
	for (size_t i = 0; i < sizeof(kGenreRules) / sizeof(kGenreRules[0]); i++) {
		char kw[64];
		fold_text(kGenreRules[i].kw, kw, sizeof(kw));
		if (kw[0] && folded_contains_word(folded, kw))
			return kGenreRules[i].label;
	}
	return NULL;
}

static bool is_generic_genre_word(const char *folded)
{
	static const char *const generic[] = {
		"unknown", "none", "other", "outro", "outros", "genre", "genero",
		"desconhecido", "desconhecida", "sem ritmo", "sem genero", "sem estilo",
		"varied", "various", "varios", "diversos", "musica", "musicas",
		"audio", "mp3", "track", "faixa", "nao identificado",
	};
	if (!folded || !folded[0]) return true;
	for (size_t i = 0; i < sizeof(generic) / sizeof(generic[0]); i++) {
		char kw[64];
		fold_text(generic[i], kw, sizeof(kw));
		if (strcmp(folded, kw) == 0) return true;
	}
	return false;
}

bool metadata_canonical_genre(const char *raw, char *out, size_t cap)
{
	if (!out || cap < 2) return false;
	out[0] = '\0';
	if (!raw || !raw[0]) return false;

	char buf[META_TEXT_MAX];
	snprintf(buf, sizeof(buf), "%s", raw);
	trim_spaces(buf);
	if (!buf[0]) return false;

	char folded[META_TEXT_MAX];
	fold_text(buf, folded, sizeof(folded));
	if (!folded[0] || is_generic_genre_word(folded)) return false;

	bool only_digits = true;
	for (const char *p = folded; *p; p++)
		if (!isdigit((unsigned char)*p)) { only_digits = false; break; }
	if (only_digits) {
		const char *g = id3v1_genre_name(atoi(folded));
		if (!g) return false;
		snprintf(buf, sizeof(buf), "%s", g);
		fold_text(buf, folded, sizeof(folded));
		if (is_generic_genre_word(folded)) return false;
	}

	const char *label = canonical_genre_label(folded);
	if (label) {
		snprintf(out, cap, "%s", label);
		return true;
	}

	// Unknown but plausible short genre word(s): keep the trimmed original
	// so genuinely new styles still get their own group. Long free-form
	// strings are almost always notes/URLs, not genres.
	if (strlen(buf) <= 32) {
		snprintf(out, cap, "%s", buf);
		trim_spaces(out);
		return out[0] != '\0';
	}
	return false;
}

// Parse ID3v2 TCON/TCO strings such as "(17)", "(17)Rock", "17", "Sertanejo", "(RX)"
static void normalize_genre_string(const char *raw, char *out, size_t cap)
{
	if (!out || cap < 2)
		return;
	out[0] = '\0';
	if (!raw || !raw[0])
		return;

	char buf[META_TEXT_MAX];
	snprintf(buf, sizeof(buf), "%s", raw);
	trim_spaces(buf);
	if (!buf[0])
		return;

	if (buf[0] == '(') {
		const char *p = buf + 1;
		if (p[0] == 'R' && p[1] == 'X' && p[2] == ')') {
			{
				char raw2[META_TEXT_MAX];
				snprintf(raw2, sizeof(raw2), "%s", p[3] ? (p + 3) : "Remix");
				trim_spaces(raw2);
				if (!metadata_canonical_genre(raw2, out, cap))
					snprintf(out, cap, "%s", raw2);
			}
			return;
		}
		if (p[0] == 'C' && p[1] == 'R' && p[2] == ')') {
			{
				char raw2[META_TEXT_MAX];
				snprintf(raw2, sizeof(raw2), "%s", p[3] ? (p + 3) : "Cover");
				trim_spaces(raw2);
				if (!metadata_canonical_genre(raw2, out, cap))
					snprintf(out, cap, "%s", raw2);
			}
			return;
		}
		if (isdigit((unsigned char)*p)) {
			int num = 0;
			while (isdigit((unsigned char)*p)) {
				num = num * 10 + (*p - '0');
				p++;
			}
			if (*p == ')') {
				p++;
				while (*p == ' ')
					p++;
				if (*p != '\0' && *p != '(') {
					char raw2[META_TEXT_MAX];
					snprintf(raw2, sizeof(raw2), "%s", p);
					trim_spaces(raw2);
					if (!metadata_canonical_genre(raw2, out, cap))
						snprintf(out, cap, "%s", raw2);
					return;
				}
				const char *g = id3v1_genre_name(num);
				if (g) {
					if (!metadata_canonical_genre(g, out, cap))
						snprintf(out, cap, "%s", g);
					return;
				}
			}
		}
	}

	bool all_digits = true;
	for (const char *p = buf; *p; p++) {
		if (!isdigit((unsigned char)*p)) {
			all_digits = false;
			break;
		}
	}
	if (all_digits) {
		int num = atoi(buf);
		const char *g = id3v1_genre_name(num);
		if (g && !metadata_canonical_genre(g, out, cap))
			snprintf(out, cap, "%s", g);
		return;
	}

	if (strcasecmp(buf, "unknown") == 0 || strcasecmp(buf, "none") == 0 ||
	    strcasecmp(buf, "other") == 0 || strcasecmp(buf, "genre") == 0 ||
	    strcasecmp(buf, "desconhecido") == 0) {
		return;
	}

	metadata_canonical_genre(buf, out, cap);
}

static size_t append_utf8_cp(char *dst, size_t pos, size_t cap, uint32_t cp)
{
	if (cp == 0 || pos + 5 >= cap)
		return pos;
	if (cp < 0x80) {
		dst[pos++] = (char)cp;
	} else if (cp < 0x800) {
		dst[pos++] = (char)(0xC0 | (cp >> 6));
		dst[pos++] = (char)(0x80 | (cp & 0x3F));
	} else if (cp < 0x10000) {
		dst[pos++] = (char)(0xE0 | (cp >> 12));
		dst[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
		dst[pos++] = (char)(0x80 | (cp & 0x3F));
	} else if (cp <= 0x10FFFF) {
		dst[pos++] = (char)(0xF0 | (cp >> 18));
		dst[pos++] = (char)(0x80 | ((cp >> 12) & 0x3F));
		dst[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
		dst[pos++] = (char)(0x80 | (cp & 0x3F));
	}
	return pos;
}

static void decode_id3_string(const uint8_t *data, size_t len, uint8_t encoding, char *out, size_t out_cap)
{
	if (!data || len == 0 || out_cap < 2) {
		if (out && out_cap > 0)
			out[0] = '\0';
		return;
	}
	size_t pos = 0;

	if (encoding == 0) {
		for (size_t i = 0; i < len && data[i] != 0; i++) {
			pos = append_utf8_cp(out, pos, out_cap, data[i]);
		}
	} else if (encoding == 3) {
		for (size_t i = 0; i < len && data[i] != 0 && pos + 1 < out_cap; i++) {
			out[pos++] = (char)data[i];
		}
	} else if (encoding == 1 || encoding == 2) {
		bool big_endian = (encoding == 2);
		size_t i = 0;
		if (encoding == 1 && len >= 2) {
			if (data[0] == 0xFF && data[1] == 0xFE) {
				big_endian = false;
				i = 2;
			} else if (data[0] == 0xFE && data[1] == 0xFF) {
				big_endian = true;
				i = 2;
			}
		}
		while (i + 1 < len) {
			uint16_t u = big_endian ? (uint16_t)(((uint16_t)data[i] << 8) | data[i + 1])
			                        : (uint16_t)((uint16_t)data[i] | ((uint16_t)data[i + 1] << 8));
			i += 2;
			if (u == 0)
				break;
			uint32_t cp = u;
			if (u >= 0xD800 && u <= 0xDBFF && i + 1 < len) {
				uint16_t low = big_endian ? (uint16_t)(((uint16_t)data[i] << 8) | data[i + 1])
				                          : (uint16_t)((uint16_t)data[i] | ((uint16_t)data[i + 1] << 8));
				if (low >= 0xDC00 && low <= 0xDFFF) {
					cp = 0x10000u + (((uint32_t)(u - 0xD800u) << 10) | (uint32_t)(low - 0xDC00u));
					i += 2;
				}
			}
			pos = append_utf8_cp(out, pos, out_cap, cp);
		}
	}

	out[pos] = '\0';
	trim_spaces(out);
}

// Chunked reads (max 64 KB per syscall) so Xbox 360 NtReadFile handles multi-MB ID3v2/cover blobs reliably on USB/HDD
static size_t read_up_to(int fd, void *buf, size_t n)
{
	uint8_t *p = (uint8_t *)buf;
	size_t got = 0;
	while (got < n) {
		size_t want = n - got;
		if (want > READ_CHUNK_BYTES)
			want = READ_CHUNK_BYTES;
		ssize_t r = read(fd, p + got, want);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (r == 0)
			break;
		got += (size_t)r;
	}
	return got;
}

static bool read_exact(int fd, void *buf, size_t n)
{
	return read_up_to(fd, buf, n) == n;
}

static bool decode_art_blob(TrackMetadata *meta, const uint8_t *blob, size_t blob_len)
{
	if (!meta || !blob || blob_len < 16 || blob_len > MAX_ART_BLOB_BYTES)
		return false;

	int iw = 0, ih = 0, icomp = 0;
	if (!stbi_info_from_memory(blob, (int)blob_len, &iw, &ih, &icomp))
		return false;
	if (iw <= 0 || ih <= 0 || (uint64_t)iw * (uint64_t)ih > 25000000ULL)
		return false;

	int w = 0, h = 0, comp = 0;
	unsigned char *rgba = stbi_load_from_memory(blob, (int)blob_len, &w, &h, &comp, 4);
	if (!rgba || w <= 0 || h <= 0) {
		if (rgba)
			stbi_image_free(rgba);
		return false;
	}

	uint32_t *dst = (uint32_t *)malloc((size_t)META_ART_SIZE * META_ART_SIZE * sizeof(uint32_t));
	if (!dst) {
		stbi_image_free(rgba);
		return false;
	}

	int side = w < h ? w : h;
	int off_x = (w - side) / 2;
	int off_y = (h - side) / 2;

	double acc_r = 0.0, acc_g = 0.0, acc_b = 0.0, acc_w = 0.0;

	for (int y = 0; y < META_ART_SIZE; y++) {
		float fy = ((float)y + 0.5f) * (float)side / (float)META_ART_SIZE - 0.5f;
		int y0 = (int)floorf(fy);
		float ty = fy - (float)y0;
		if (y0 < 0) { y0 = 0; ty = 0.0f; }
		int y1 = y0 + 1;
		if (y1 >= side) y1 = side - 1;
		int sy0 = off_y + y0;
		int sy1 = off_y + y1;

		for (int x = 0; x < META_ART_SIZE; x++) {
			float fx = ((float)x + 0.5f) * (float)side / (float)META_ART_SIZE - 0.5f;
			int x0 = (int)floorf(fx);
			float tx = fx - (float)x0;
			if (x0 < 0) { x0 = 0; tx = 0.0f; }
			int x1 = x0 + 1;
			if (x1 >= side) x1 = side - 1;
			int sx0 = off_x + x0;
			int sx1 = off_x + x1;

			const unsigned char *p00 = rgba + ((size_t)sy0 * (size_t)w + (size_t)sx0) * 4;
			const unsigned char *p10 = rgba + ((size_t)sy0 * (size_t)w + (size_t)sx1) * 4;
			const unsigned char *p01 = rgba + ((size_t)sy1 * (size_t)w + (size_t)sx0) * 4;
			const unsigned char *p11 = rgba + ((size_t)sy1 * (size_t)w + (size_t)sx1) * 4;

			float w00 = (1.0f - tx) * (1.0f - ty);
			float w10 = tx * (1.0f - ty);
			float w01 = (1.0f - tx) * ty;
			float w11 = tx * ty;

			float rf = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
			float gf = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
			float bf = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;

			uint32_t r = (uint32_t)(rf + 0.5f);
			uint32_t g = (uint32_t)(gf + 0.5f);
			uint32_t b = (uint32_t)(bf + 0.5f);
			if (r > 255) r = 255;
			if (g > 255) g = 255;
			if (b > 255) b = 255;

			dst[y * META_ART_SIZE + x] = 0xFF000000u | (r << 16) | (g << 8) | b;

			if (((x | y) & 3) == 0) {
				float rn = rf / 255.0f;
				float gn = gf / 255.0f;
				float bn = bf / 255.0f;
				float cmax = rn > gn ? (rn > bn ? rn : bn) : (gn > bn ? gn : bn);
				float cmin = rn < gn ? (rn < bn ? rn : bn) : (gn < bn ? gn : bn);
				float sat = (cmax > 0.01f) ? (cmax - cmin) / cmax : 0.0f;
				float lum = 0.299f * rn + 0.587f * gn + 0.114f * bn;
				if (sat > 0.22f && lum > 0.15f && lum < 0.88f) {
					double wt = (double)(sat * sat);
					acc_r += rn * wt;
					acc_g += gn * wt;
					acc_b += bn * wt;
					acc_w += wt;
				}
			}
		}
	}

	stbi_image_free(rgba);

	if (meta->art_argb)
		free(meta->art_argb);
	meta->art_argb = dst;
	meta->has_art = true;

	if (acc_w > 1.0) {
		float ar = (float)(acc_r / acc_w);
		float ag = (float)(acc_g / acc_w);
		float ab = (float)(acc_b / acc_w);
		float peak = ar > ag ? (ar > ab ? ar : ab) : (ag > ab ? ag : ab);
		if (peak > 0.05f && peak < 0.78f) {
			float boost = 0.78f / peak;
			ar *= boost;
			ag *= boost;
			ab *= boost;
		}
		meta->accent_r = ar > 1.0f ? 1.0f : ar;
		meta->accent_g = ag > 1.0f ? 1.0f : ag;
		meta->accent_b = ab > 1.0f ? 1.0f : ab;
	}
	return true;
}

static bool is_valid_id3_frame_id(const uint8_t *p)
{
	for (int i = 0; i < 4; i++) {
		if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
			return false;
	}
	return true;
}

static bool is_valid_id3v22_frame_id(const uint8_t *p)
{
	for (int i = 0; i < 3; i++) {
		if (!((p[i] >= 'A' && p[i] <= 'Z') || (p[i] >= '0' && p[i] <= '9')))
			return false;
	}
	return true;
}

static size_t deunsync_copy(const uint8_t *src, size_t len, uint8_t *dst)
{
	size_t o = 0;
	for (size_t i = 0; i < len; i++) {
		dst[o++] = src[i];
		if (src[i] == 0xFF && i + 1 < len && src[i + 1] == 0x00)
			i++;
	}
	return o;
}

static bool is_image_magic_at(const uint8_t *p, size_t rem)
{
	if (rem < 16)
		return false;
	// JPEG: FF D8 FF (valid marker byte >= 0xC0)
	if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF && p[3] >= 0xC0)
		return true;
	// PNG: 89 50 4E 47 0D 0A 1A 0A
	if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G' &&
	    p[4] == 0x0D && p[5] == 0x0A && p[6] == 0x1A && p[7] == 0x0A)
		return true;
	// GIF: GIF87a / GIF89a
	if (p[0] == 'G' && p[1] == 'I' && p[2] == 'F' && p[3] == '8' &&
	    (p[4] == '7' || p[4] == '9') && p[5] == 'a')
		return true;
	// BMP: BM + plausible header size (12/40/52/56/108/124)
	if (p[0] == 'B' && p[1] == 'M' && rem >= 54) {
		uint32_t dib = read_le32(p + 14);
		if (dib == 12 || dib == 40 || dib == 52 || dib == 56 || dib == 108 || dib == 124)
			return true;
	}
	return false;
}

static bool decode_art_blob_with_unsync_fallback(TrackMetadata *meta, const uint8_t *blob, size_t blob_len)
{
	if (decode_art_blob(meta, blob, blob_len))
		return true;

	// Some buggy Android MP3 taggers unsynchronize APIC JPEG data without setting the ID3 unsync flag
	if (blob_len >= 32 && blob_len <= MAX_ART_BLOB_BYTES &&
	    blob[0] == 0xFF && blob[1] == 0x00 && blob[2] == 0xD8) {
		uint8_t *clean = (uint8_t *)malloc(blob_len);
		if (clean) {
			size_t clen = deunsync_copy(blob, blob_len, clean);
			bool ok = decode_art_blob(meta, clean, clen);
			free(clean);
			if (ok)
				return true;
		}
	}
	if (blob_len >= 32 && blob_len <= MAX_ART_BLOB_BYTES &&
	    blob[0] == 0xFF && blob[1] == 0xD8 && blob[2] == 0xFF) {
		// Check if there are FF 00 pairs inside the JPEG header before SOS (FF DA) — strong sign of ID3 unsync
		bool has_header_ff00 = false;
		size_t lim = blob_len < 1024 ? blob_len : 1024;
		for (size_t i = 2; i + 2 < lim; i++) {
			if (blob[i] == 0xFF && blob[i + 1] == 0xDA)
				break;
			if (blob[i] == 0xFF && blob[i + 1] == 0x00 && blob[i + 2] >= 0xC0) {
				has_header_ff00 = true;
				break;
			}
		}
		if (has_header_ff00) {
			uint8_t *clean = (uint8_t *)malloc(blob_len);
			if (clean) {
				size_t clen = deunsync_copy(blob, blob_len, clean);
				bool ok = decode_art_blob(meta, clean, clen);
				free(clean);
				if (ok)
					return true;
			}
		}
	}
	return false;
}

static bool decode_art_blob_smart(TrackMetadata *meta, const uint8_t *blob, size_t blob_len)
{
	if (!blob || blob_len < 16)
		return false;
	if (decode_art_blob_with_unsync_fallback(meta, blob, blob_len))
		return true;

	size_t scan_lim = blob_len < 4096 ? blob_len : 4096;
	for (size_t i = 1; i + 16 < scan_lim; i++) {
		bool unsync_jpg = (blob[i] == 0xFF && blob[i + 1] == 0x00 && blob[i + 2] == 0xD8);
		if (is_image_magic_at(blob + i, blob_len - i) || unsync_jpg) {
			if (decode_art_blob_with_unsync_fallback(meta, blob + i, blob_len - i))
				return true;
		}
	}
	return false;
}

// Nuclear fallback: scan an entire ID3v2/file buffer for valid embedded JPEG/PNG/GIF/BMP covers,
// preferring the largest valid image (>= 64x64) so tiny EXIF thumbnails inside APP1 are skipped.
static bool scan_buffer_for_best_image(TrackMetadata *meta, const uint8_t *buf, size_t len)
{
	if (!meta || !buf || len < 32)
		return false;

	size_t best_off = 0;
	uint64_t best_area = 0;
	bool found_any = false;
	int candidates_checked = 0;

	for (size_t i = 0; i + 16 < len && candidates_checked < 48; i++) {
		if (!is_image_magic_at(buf + i, len - i))
			continue;
		candidates_checked++;
		int w = 0, h = 0, comp = 0;
		size_t avail = len - i;
		if (avail > MAX_ART_BLOB_BYTES)
			avail = MAX_ART_BLOB_BYTES;
		if (stbi_info_from_memory(buf + i, (int)avail, &w, &h, &comp) &&
		    w >= 32 && h >= 32 && (uint64_t)w * (uint64_t)h <= 25000000ULL) {
			uint64_t area = (uint64_t)w * (uint64_t)h;
			if (!found_any || area > best_area) {
				best_area = area;
				best_off = i;
				found_any = true;
				// If we already found a good cover (>= 200x200), try decoding it directly if it's near the start
				if (w >= 200 && h >= 200 && decode_art_blob(meta, buf + i, avail))
					return true;
			}
		}
	}

	if (found_any) {
		size_t avail = len - best_off;
		if (avail > MAX_ART_BLOB_BYTES)
			avail = MAX_ART_BLOB_BYTES;
		if (decode_art_blob_with_unsync_fallback(meta, buf + best_off, avail))
			return true;
	}

	// Second pass: look for unsynced JPEG markers (FF 00 D8)
	for (size_t i = 0; i + 32 < len; i++) {
		if (buf[i] == 0xFF && buf[i + 1] == 0x00 && buf[i + 2] == 0xD8) {
			size_t avail = len - i;
			if (avail > MAX_ART_BLOB_BYTES)
				avail = MAX_ART_BLOB_BYTES;
			if (decode_art_blob_with_unsync_fallback(meta, buf + i, avail))
				return true;
		}
	}
	return false;
}

// Returns true if art was decoded (and updates *has_front_cover when pic_type == 3).
static bool decode_apic_payload(
	TrackMetadata *meta, const uint8_t *fdp, size_t fsize, bool is_v22, bool *has_front_cover)
{
	if (!meta || !fdp || fsize < 8)
		return false;
	if (meta->has_art && has_front_cover && *has_front_cover)
		return false;

	if (is_v22) {
		// ID3v2.2 PIC: [enc(1)] [fmt(3)] [pic_type(1)] [desc(NUL)] [image]
		uint8_t enc = fdp[0];
		uint8_t pic_type = fdp[4];
		if (meta->has_art && pic_type != 3)
			return false;
		if (memcmp(fdp + 1, "-->", 3) == 0)
			return false;
		size_t i = 5;
		if (enc == 1 || enc == 2) {
			while (i + 1 < fsize && !(fdp[i] == 0 && fdp[i + 1] == 0))
				i += 2;
			if (i + 1 < fsize) i += 2;
		} else {
			while (i < fsize && fdp[i] != 0)
				i++;
			if (i < fsize) i++;
		}
		bool ok = (i < fsize && decode_art_blob_smart(meta, fdp + i, fsize - i));
		if (!ok)
			ok = decode_art_blob_smart(meta, fdp + 4, fsize - 4);
		if (ok && has_front_cover && pic_type == 3)
			*has_front_cover = true;
		return ok;
	}

	// ID3v2.3 / v2.4 APIC: [enc(1)] [mime(NUL)] [pic_type(1)] [desc(NUL or NUL-NUL)] [image]
	uint8_t enc = fdp[0];
	size_t i = 1;
	size_t mime_start = i;
	while (i < fsize && fdp[i] != 0)
		i++;
	size_t mime_len = i - mime_start;
	// External URL reference ("-->") has no embedded pixels
	if (mime_len == 3 && memcmp(fdp + mime_start, "-->", 3) == 0)
		return false;

	uint8_t pic_type = 3;
	if (i + 1 < fsize) {
		i++; // skip NUL after mime
		pic_type = fdp[i++];
		if (meta->has_art && pic_type != 3)
			return false;

		size_t desc_start = i;
		if (enc == 1 || enc == 2) {
			while (i + 1 < fsize && !(fdp[i] == 0 && fdp[i + 1] == 0))
				i += 2;
			if (i + 1 < fsize)
				i += 2;
		} else {
			while (i < fsize && fdp[i] != 0)
				i++;
			if (i < fsize)
				i++;
		}
		if (i < fsize && decode_art_blob_smart(meta, fdp + i, fsize - i)) {
			if (has_front_cover && pic_type == 3)
				*has_front_cover = true;
			return true;
		}
		// Fallback for buggy Android taggers that emit a single 0x00 for empty UTF-16 description
		if (desc_start + 1 < fsize && fdp[desc_start] == 0 &&
		    decode_art_blob_smart(meta, fdp + desc_start + 1, fsize - (desc_start + 1))) {
			if (has_front_cover && pic_type == 3)
				*has_front_cover = true;
			return true;
		}
	}

	if (!meta->has_art || pic_type == 3) {
		if (decode_art_blob_smart(meta, fdp, fsize)) {
			if (has_front_cover && pic_type == 3)
				*has_front_cover = true;
			return true;
		}
	}
	return false;
}

static bool frame_lands_cleanly(const uint8_t *buf, size_t tag_size, size_t next_pos, bool is_v22)
{
	if (next_pos > tag_size)
		return false;
	if (next_pos == tag_size || buf[next_pos] == 0)
		return true;
	if (is_v22)
		return (next_pos + 3 <= tag_size && is_valid_id3v22_frame_id(buf + next_pos));
	return (next_pos + 4 <= tag_size && is_valid_id3_frame_id(buf + next_pos));
}

static bool parse_id3v2_at(TrackMetadata *meta, int fd, off_t base_offset, off_t *out_next_offset, bool *has_front_cover)
{
	if (out_next_offset)
		*out_next_offset = base_offset;

	uint8_t hdr[10];
	if (lseek(fd, base_offset, SEEK_SET) < 0 || !read_exact(fd, hdr, 10))
		return false;
	if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3')
		return false;
	if (hdr[3] < 2 || hdr[3] > 4)
		return false;

	uint8_t ver = hdr[3];
	uint8_t flags = hdr[5];
	uint32_t declared_size = read_syncsafe32(hdr + 6);
	if (declared_size == 0 || declared_size > MAX_ID3_SCAN_BYTES)
		return false;

	if (out_next_offset) {
		off_t footer_extra = (ver == 4 && (flags & 0x10u)) ? 10 : 0;
		*out_next_offset = base_offset + 10 + (off_t)declared_size + footer_extra;
	}

	uint8_t *buf = (uint8_t *)malloc(declared_size);
	if (!buf)
		return true;

	// Use chunked read_up_to so slightly oversized tag_size headers still parse every available byte
	size_t tag_size = read_up_to(fd, buf, declared_size);
	if (tag_size < 6) {
		free(buf);
		return true;
	}

	if ((flags & 0x80u) && ver < 4) {
		tag_size = deunsync_copy(buf, tag_size, buf);
	}

	size_t pos = 0;
	if ((flags & 0x40u) && pos + 4 <= tag_size) {
		if (ver == 4) {
			uint32_t ext_size = read_syncsafe32(buf + pos);
			if (ext_size >= 6 && pos + ext_size <= tag_size)
				pos += ext_size;
		} else {
			// ID3v2.3 extended header size may exclude (+4) or include (+0) the 4-byte size field
			uint32_t ext_size = read_be32(buf + pos);
			size_t cand_excl = pos + 4 + (size_t)ext_size;
			size_t cand_incl = pos + (size_t)ext_size;
			if (frame_lands_cleanly(buf, tag_size, cand_excl, false))
				pos = cand_excl;
			else if (ext_size >= 6 && frame_lands_cleanly(buf, tag_size, cand_incl, false))
				pos = cand_incl;
		}
	}

	while (pos < tag_size) {
		if (ver == 2) {
			if (pos + 6 > tag_size || buf[pos] == 0)
				break;
			if (!is_valid_id3v22_frame_id(buf + pos))
				break;
			char fid[4] = { (char)buf[pos], (char)buf[pos + 1], (char)buf[pos + 2], '\0' };
			uint32_t fsize = read_be24(buf + pos + 3);
			pos += 6;
			if (fsize == 0)
				continue; // Do NOT abort on empty frames!
			if (pos + fsize > tag_size) {
				if (strcmp(fid, "PIC") == 0 && tag_size - pos > 8)
					fsize = (uint32_t)(tag_size - pos);
				else
					break;
			}
			const uint8_t *fdp = buf + pos;
			if (strcmp(fid, "TT2") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->title, sizeof(meta->title));
			else if ((strcmp(fid, "TP1") == 0 || (strcmp(fid, "TP2") == 0 && meta->artist[0] == '\0')) && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->artist, sizeof(meta->artist));
			else if (strcmp(fid, "TAL") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->album, sizeof(meta->album));
			else if (strcmp(fid, "TCO") == 0 && fsize > 1) {
				char raw_g[META_TEXT_MAX];
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], raw_g, sizeof(raw_g));
				normalize_genre_string(raw_g, meta->genre, sizeof(meta->genre));
			} else if (strcmp(fid, "PIC") == 0 && fsize > 6) {
				decode_apic_payload(meta, fdp, fsize, true, has_front_cover);
			}
			pos += fsize;
		} else {
			if (pos + 10 > tag_size || buf[pos] == 0)
				break;
			if (!is_valid_id3_frame_id(buf + pos))
				break;
			char fid[5] = { (char)buf[pos], (char)buf[pos + 1], (char)buf[pos + 2], (char)buf[pos + 3], '\0' };
			uint32_t ss_size = read_syncsafe32(buf + pos + 4);
			uint32_t be_size = read_be32(buf + pos + 4);
			uint32_t fsize = (ver == 4) ? ss_size : be_size;
			uint8_t fflag1 = buf[pos + 9];

			// Auto-detect syncsafe vs plain big-endian frame sizes for both v2.4 and buggy v2.3 taggers
			if (ss_size != be_size) {
				bool ss_ok = (ss_size > 0 && frame_lands_cleanly(buf, tag_size, pos + 10 + ss_size, false));
				bool be_ok = (be_size > 0 && frame_lands_cleanly(buf, tag_size, pos + 10 + be_size, false));
				if (ver == 4 && !ss_ok && be_ok)
					fsize = be_size;
				else if (ver == 3 && !be_ok && ss_ok)
					fsize = ss_size;
			}

			pos += 10;
			if (fsize == 0)
				continue; // CRITICAL: skip zero-length frames instead of breaking before APIC!
			if (pos + fsize > tag_size) {
				if (strcmp(fid, "APIC") == 0 && tag_size - pos > 12)
					fsize = (uint32_t)(tag_size - pos);
				else
					break;
			}

			const uint8_t *fdp = buf + pos;
			size_t plen = fsize;
			uint8_t *tmp_unsync = NULL;
			char *tmp_z = NULL;
			bool encrypted = false;
			bool compressed = false;

			if (ver == 3) {
				if ((fflag1 & 0x80u) && plen > 4) {
					compressed = true;
					fdp += 4;
					plen -= 4;
				}
				if (fflag1 & 0x40u) {
					encrypted = true;
				}
				if ((fflag1 & 0x20u) && plen > 1) {
					fdp += 1;
					plen -= 1;
				}
			} else if (ver == 4) {
				if ((fflag1 & 0x40u) && plen > 1) {
					fdp += 1;
					plen -= 1;
				}
				if (fflag1 & 0x08u) {
					compressed = true;
				}
				if (fflag1 & 0x04u) {
					encrypted = true;
				}
				if ((fflag1 & 0x01u) && plen > 4) {
					fdp += 4;
					plen -= 4;
				}
				if (((flags & 0x80u) || (fflag1 & 0x02u)) && plen > 0) {
					tmp_unsync = (uint8_t *)malloc(plen);
					if (tmp_unsync) {
						plen = deunsync_copy(fdp, plen, tmp_unsync);
						fdp = tmp_unsync;
					}
				}
			}

			if (!encrypted) {
				if (compressed && plen > 6 && plen <= MAX_ART_BLOB_BYTES) {
					int zlen = 0;
					tmp_z = stbi_zlib_decode_malloc((const char *)fdp, (int)plen, &zlen);
					if (tmp_z && zlen > 0) {
						fdp = (const uint8_t *)tmp_z;
						plen = (size_t)zlen;
					}
				}

				if (strcmp(fid, "TIT2") == 0 && plen > 1)
					decode_id3_string(fdp + 1, plen - 1, fdp[0], meta->title, sizeof(meta->title));
				else if ((strcmp(fid, "TPE1") == 0 || (strcmp(fid, "TPE2") == 0 && meta->artist[0] == '\0')) && plen > 1)
					decode_id3_string(fdp + 1, plen - 1, fdp[0], meta->artist, sizeof(meta->artist));
				else if (strcmp(fid, "TALB") == 0 && plen > 1)
					decode_id3_string(fdp + 1, plen - 1, fdp[0], meta->album, sizeof(meta->album));
				else if (strcmp(fid, "TCON") == 0 && plen > 1) {
					char raw_g[META_TEXT_MAX];
					decode_id3_string(fdp + 1, plen - 1, fdp[0], raw_g, sizeof(raw_g));
					normalize_genre_string(raw_g, meta->genre, sizeof(meta->genre));
				} else if (strcmp(fid, "APIC") == 0 && plen > 8) {
					decode_apic_payload(meta, fdp, plen, false, has_front_cover);
				}
			}

			free(tmp_z);
			free(tmp_unsync);
			pos += fsize;
		}
	}

	// Nuclear fallback #1: if a corrupt earlier frame aborted the walk before APIC/PIC,
	// locate literal "APIC" / "PIC" markers inside the ID3v2 buffer directly!
	if (!meta->has_art && tag_size > 24) {
		if (ver == 4 && (flags & 0x80u)) {
			// Some taggers apply whole-tag unsynchronisation even on ID3v2.4
			tag_size = deunsync_copy(buf, tag_size, buf);
		}
		if (ver == 2) {
			for (size_t i = 0; i + 16 < tag_size && !meta->has_art; i++) {
				if (buf[i] == 'P' && buf[i + 1] == 'I' && buf[i + 2] == 'C') {
					uint32_t fsz = read_be24(buf + i + 3);
					if (fsz > 16 && i + 6 + fsz <= tag_size)
						decode_apic_payload(meta, buf + i + 6, fsz, true, has_front_cover);
				}
			}
		} else {
			for (size_t i = 0; i + 20 < tag_size && !meta->has_art; i++) {
				if (buf[i] == 'A' && buf[i + 1] == 'P' && buf[i + 2] == 'I' && buf[i + 3] == 'C') {
					size_t rem = tag_size - (i + 10);
					uint32_t fsz = (ver == 4) ? read_syncsafe32(buf + i + 4) : read_be32(buf + i + 4);
					if (fsz < 16 || fsz > rem) {
						uint32_t alt = (ver == 4) ? read_be32(buf + i + 4) : read_syncsafe32(buf + i + 4);
						fsz = (alt >= 16 && alt <= rem) ? alt : (uint32_t)rem;
					}
					decode_apic_payload(meta, buf + i + 10, fsz, false, has_front_cover);
				}
			}
		}
	}

	// Nuclear fallback #2: scan the ID3v2 buffer for raw embedded JPEG/PNG/GIF/BMP image data
	if (!meta->has_art && tag_size > 32) {
		scan_buffer_for_best_image(meta, buf, tag_size);
	}

	free(buf);
	return true;
}

// Parse APEv2 tag at EOF (before optional 128-byte ID3v1 tag) for "Cover Art (Front)"
static void parse_apev2_cover(TrackMetadata *meta, int fd)
{
	if (!meta || meta->has_art)
		return;
	off_t end = lseek(fd, 0, SEEK_END);
	if (end < 64)
		return;

	off_t candidates[2] = { end - 32, end >= 160 ? (end - 128 - 32) : -1 };
	for (int c = 0; c < 2; c++) {
		if (candidates[c] < 0)
			continue;
		uint8_t foot[32];
		if (lseek(fd, candidates[c], SEEK_SET) < 0 || !read_exact(fd, foot, 32))
			continue;
		if (memcmp(foot, "APETAGEX", 8) != 0)
			continue;
		uint32_t ape_size = read_le32(foot + 12);
		uint32_t item_count = read_le32(foot + 16);
		if (ape_size < 32 || ape_size > MAX_ID3_SCAN_BYTES || item_count == 0 || item_count > 256)
			continue;
		off_t data_start = candidates[c] + 32 - (off_t)ape_size;
		if (data_start < 0)
			continue;
		size_t body_len = (size_t)(ape_size - 32);
		uint8_t *body = (uint8_t *)malloc(body_len);
		if (!body)
			return;
		if (lseek(fd, data_start, SEEK_SET) >= 0 && read_exact(fd, body, body_len)) {
			size_t p = 0;
			for (uint32_t it = 0; it < item_count && p + 8 < body_len && !meta->has_art; it++) {
				uint32_t vlen = read_le32(body + p);
				uint32_t iflags = read_le32(body + p + 4);
				p += 8;
				size_t kstart = p;
				while (p < body_len && body[p] != 0)
					p++;
				if (p >= body_len)
					break;
				const char *key = (const char *)(body + kstart);
				p++; // skip NUL
				if (p + vlen > body_len)
					break;
				bool is_binary = ((iflags & 0x06u) == 0x02u);
				if (is_binary && vlen > 16 &&
				    (strcasecmp(key, "Cover Art (Front)") == 0 || strcasecmp(key, "Cover Art (Other)") == 0)) {
					// APEv2 binary cover format: [filename\0][raw image bytes]
					size_t z = 0;
					while (z < vlen && body[p + z] != 0)
						z++;
					if (z + 1 < vlen)
						decode_art_blob_smart(meta, body + p + z + 1, vlen - (z + 1));
					else
						decode_art_blob_smart(meta, body + p, vlen);
				}
				p += vlen;
			}
		}
		free(body);
		return;
	}
}

// Parse ID3v2.4 footer ("3DI") placed at the end of an MP3 file
static void parse_id3v2_footer(TrackMetadata *meta, int fd, bool *has_front_cover)
{
	if (!meta || meta->has_art)
		return;
	off_t end = lseek(fd, 0, SEEK_END);
	if (end < 32)
		return;

	off_t candidates[2] = { end - 10, end >= 138 ? (end - 128 - 10) : -1 };
	for (int c = 0; c < 2; c++) {
		if (candidates[c] < 0)
			continue;
		uint8_t foot[10];
		if (lseek(fd, candidates[c], SEEK_SET) < 0 || !read_exact(fd, foot, 10))
			continue;
		if (foot[0] == '3' && foot[1] == 'D' && foot[2] == 'I') {
			uint32_t sz = read_syncsafe32(foot + 6);
			off_t start = candidates[c] - (off_t)sz - 10;
			if (start >= 0 && sz > 0 && sz <= MAX_ID3_SCAN_BYTES) {
				parse_id3v2_at(meta, fd, start, NULL, has_front_cover);
				return;
			}
		}
	}
}

static void parse_id3v2(TrackMetadata *meta, int fd)
{
	bool has_front_cover = false;
	off_t off = 0;

	// Allow leading null/junk bytes before "ID3" (up to 4 KB)
	uint8_t probe[4096];
	if (lseek(fd, 0, SEEK_SET) < 0)
		return;
	size_t pn = read_up_to(fd, probe, sizeof(probe));
	bool found_id3 = false;
	if (pn >= 10) {
		for (size_t i = 0; i + 10 <= pn; i++) {
			if (probe[i] == 'I' && probe[i + 1] == 'D' && probe[i + 2] == '3' &&
			    probe[i + 3] >= 2 && probe[i + 3] <= 4 && probe[i + 4] == 0) {
				off = (off_t)i;
				found_id3 = true;
				break;
			}
		}
	}

	// Parse up to 3 stacked consecutive ID3v2 tags (some Android taggers prepend a second ID3v2 header!)
	if (found_id3) {
		for (int stack = 0; stack < 3; stack++) {
			off_t next_off = off;
			if (!parse_id3v2_at(meta, fd, off, &next_off, &has_front_cover))
				break;
			if (next_off <= off)
				break;
			off = next_off;
			// Skip up to 64 bytes of zero padding between stacked ID3v2 tags
			uint8_t peek[64];
			if (lseek(fd, off, SEEK_SET) < 0)
				break;
			size_t kn = read_up_to(fd, peek, sizeof(peek));
			bool found_next = false;
			for (size_t j = 0; j + 10 <= kn; j++) {
				if (peek[j] == 0)
					continue;
				if (peek[j] == 'I' && peek[j + 1] == 'D' && peek[j + 2] == '3' &&
				    peek[j + 3] >= 2 && peek[j + 3] <= 4) {
					off += (off_t)j;
					found_next = true;
				}
				break;
			}
			if (!found_next)
				break;
		}
	}

	if (!meta->has_art)
		parse_id3v2_footer(meta, fd, &has_front_cover);
	if (!meta->has_art)
		parse_apev2_cover(meta, fd);

	// Final safety net for non-standard MP3s without an offset-0 ID3 header: scan first 256 KB
	if (!meta->has_art && !found_id3) {
		const size_t raw_cap = 256 * 1024;
		uint8_t *raw = (uint8_t *)malloc(raw_cap);
		if (raw) {
			if (lseek(fd, 0, SEEK_SET) >= 0) {
				size_t rn = read_up_to(fd, raw, raw_cap);
				if (rn > 64)
					scan_buffer_for_best_image(meta, raw, rn);
			}
			free(raw);
		}
	}
}

static void parse_id3v1(TrackMetadata *meta, int fd)
{
	off_t end = lseek(fd, 0, SEEK_END);
	if (end < 128)
		return;
	if (lseek(fd, end - 128, SEEK_SET) < 0)
		return;
	uint8_t tag[128];
	if (!read_exact(fd, tag, 128))
		return;
	if (tag[0] != 'T' || tag[1] != 'A' || tag[2] != 'G')
		return;

	char tmp[64];
	decode_id3_string(tag + 3, 30, 0, tmp, sizeof(tmp));
	if (tmp[0])
		snprintf(meta->title, sizeof(meta->title), "%s", tmp);

	decode_id3_string(tag + 33, 30, 0, tmp, sizeof(tmp));
	if (tmp[0] && meta->artist[0] == '\0')
		snprintf(meta->artist, sizeof(meta->artist), "%s", tmp);

	decode_id3_string(tag + 63, 30, 0, tmp, sizeof(tmp));
	if (tmp[0] && meta->album[0] == '\0')
		snprintf(meta->album, sizeof(meta->album), "%s", tmp);

	if (meta->genre[0] == '\0') {
		const char *g = id3v1_genre_name((int)tag[127]);
		if (g)
			snprintf(meta->genre, sizeof(meta->genre), "%s", g);
	}
}

static bool strncasecmp_lit(const char *s, const char *lit, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!s[i] || tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
			return false;
	}
	return true;
}

static int b64_val(unsigned char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}

static void decode_flac_picture_block(TrackMetadata *meta, const uint8_t *buf, size_t blen)
{
	if (!meta || !buf || blen < 32 || meta->has_art)
		return;
	size_t p = 4;
	if (p + 4 > blen) return;
	uint32_t mime_len = read_be32(buf + p);
	p += 4 + mime_len;
	if (p + 4 > blen) return;
	uint32_t desc_len = read_be32(buf + p);
	p += 4 + desc_len + 16;
	if (p + 4 > blen) return;
	uint32_t data_len = read_be32(buf + p);
	p += 4;
	if (p + data_len <= blen)
		decode_art_blob_smart(meta, buf + p, data_len);
}

static void decode_vorbis_b64_picture(TrackMetadata *meta, const char *b64, size_t len)
{
	if (!meta || !b64 || len < 48 || meta->has_art)
		return;
	size_t max_out = (len / 4) * 3 + 4;
	if (max_out > MAX_ART_BLOB_BYTES + 1024)
		return;
	uint8_t *out = (uint8_t *)malloc(max_out);
	if (!out)
		return;
	size_t o = 0;
	uint32_t acc = 0;
	int bits = 0;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)b64[i];
		if (c == '=') break;
		int v = b64_val(c);
		if (v < 0) continue;
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o < max_out)
				out[o++] = (uint8_t)((acc >> bits) & 0xFFu);
		}
	}
	decode_flac_picture_block(meta, out, o);
	free(out);
}

static void apply_vorbis_kv(TrackMetadata *meta, const char *kv, size_t len)
{
	if (len > 6 && strncasecmp_lit(kv, "TITLE=", 6)) {
		size_t copy = len - 6;
		if (copy >= sizeof(meta->title))
			copy = sizeof(meta->title) - 1;
		memcpy(meta->title, kv + 6, copy);
		meta->title[copy] = '\0';
		trim_spaces(meta->title);
	} else if (len > 7 && strncasecmp_lit(kv, "ARTIST=", 7)) {
		size_t copy = len - 7;
		if (copy >= sizeof(meta->artist))
			copy = sizeof(meta->artist) - 1;
		memcpy(meta->artist, kv + 7, copy);
		meta->artist[copy] = '\0';
		trim_spaces(meta->artist);
	} else if (len > 12 && strncasecmp_lit(kv, "ALBUMARTIST=", 12) && meta->artist[0] == '\0') {
		size_t copy = len - 12;
		if (copy >= sizeof(meta->artist))
			copy = sizeof(meta->artist) - 1;
		memcpy(meta->artist, kv + 12, copy);
		meta->artist[copy] = '\0';
		trim_spaces(meta->artist);
	} else if (len > 6 && strncasecmp_lit(kv, "ALBUM=", 6)) {
		size_t copy = len - 6;
		if (copy >= sizeof(meta->album))
			copy = sizeof(meta->album) - 1;
		memcpy(meta->album, kv + 6, copy);
		meta->album[copy] = '\0';
		trim_spaces(meta->album);
	} else if (len > 6 && strncasecmp_lit(kv, "GENRE=", 6)) {
		char raw_g[META_TEXT_MAX];
		size_t copy = len - 6;
		if (copy >= sizeof(raw_g))
			copy = sizeof(raw_g) - 1;
		memcpy(raw_g, kv + 6, copy);
		raw_g[copy] = '\0';
		normalize_genre_string(raw_g, meta->genre, sizeof(meta->genre));
	} else if (len > 23 && strncasecmp_lit(kv, "METADATA_BLOCK_PICTURE=", 23) && !meta->has_art) {
		decode_vorbis_b64_picture(meta, kv + 23, len - 23);
	}
}

void metadata_apply_vorbis_comments(TrackMetadata *meta, char **comment_list, int comment_count)
{
	if (!meta || !comment_list || comment_count <= 0)
		return;
	for (int i = 0; i < comment_count; i++) {
		if (comment_list[i])
			apply_vorbis_kv(meta, comment_list[i], strlen(comment_list[i]));
	}
}

static void parse_flac_blocks(TrackMetadata *meta, int fd)
{
	uint8_t magic[4];
	if (lseek(fd, 0, SEEK_SET) < 0 || !read_exact(fd, magic, 4))
		return;
	if (memcmp(magic, "fLaC", 4) != 0)
		return;

	for (int blocks = 0; blocks < 64; blocks++) {
		uint8_t bh[4];
		if (!read_exact(fd, bh, 4))
			break;
		bool is_last = (bh[0] & 0x80u) != 0;
		uint8_t btype = bh[0] & 0x7Fu;
		uint32_t blen = read_be24(bh + 1);

		if (btype == 4 && blen > 8 && blen <= 256 * 1024) {
			uint8_t *buf = (uint8_t *)malloc(blen);
			if (buf && read_exact(fd, buf, blen)) {
				size_t p = 0;
				uint32_t vlen = read_le32(buf + p);
				p += 4;
				if (p + vlen + 4 <= blen) {
					p += vlen;
					uint32_t count = read_le32(buf + p);
					p += 4;
					for (uint32_t c = 0; c < count && p + 4 <= blen; c++) {
						uint32_t clen = read_le32(buf + p);
						p += 4;
						if (p + clen > blen)
							break;
						apply_vorbis_kv(meta, (const char *)(buf + p), clen);
						p += clen;
					}
				}
			}
			free(buf);
		} else if (btype == 6 && blen > 32 && blen <= MAX_ART_BLOB_BYTES && !meta->has_art) {
			uint8_t *buf = (uint8_t *)malloc(blen);
			if (buf && read_exact(fd, buf, blen)) {
				decode_flac_picture_block(meta, buf, blen);
			}
			free(buf);
		} else {
			if (lseek(fd, (off_t)blen, SEEK_CUR) < 0)
				break;
		}

		if (is_last)
			break;
	}
}

bool metadata_is_image_filename(const char *name)
{
	if (!name || !name[0])
		return false;
	const char *dot = strrchr(name, '.');
	if (!dot || dot == name)
		return false;
	return (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0 ||
	        strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0 ||
	        strcasecmp(dot, ".gif") == 0);
}

static bool load_image_file_into_meta(TrackMetadata *meta, const char *img_path)
{
	if (!meta || !img_path || !img_path[0])
		return false;
	int fd = open(img_path, O_RDONLY);
	if (fd < 0)
		return false;
	off_t sz = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	bool ok = false;
	if (sz > 16 && sz <= MAX_ART_BLOB_BYTES) {
		uint8_t *blob = (uint8_t *)malloc((size_t)sz);
		if (blob) {
			if (read_exact(fd, blob, (size_t)sz))
				ok = decode_art_blob(meta, blob, (size_t)sz);
			free(blob);
		}
	}
	close(fd);
	return ok;
}

static void extract_drive_root(const char *track_path, char *out, size_t cap)
{
	out[0] = '\0';
	if (!track_path || cap < 8)
		return;
	const char *colon = strchr(track_path, ':');
	if (colon && (size_t)(colon - track_path) + 3 < cap) {
		size_t n = (size_t)(colon - track_path) + 1;
		memcpy(out, track_path, n);
		out[n] = '/';
		out[n + 1] = '\0';
	}
}

static void extract_track_stem(const char *track_path, char *out, size_t cap)
{
	out[0] = '\0';
	if (!track_path || cap < 2)
		return;
	const char *slash = strrchr(track_path, '/');
	const char *bslash = strrchr(track_path, '\\');
	if (bslash && (!slash || bslash > slash))
		slash = bslash;
	const char *base = slash ? (slash + 1) : track_path;
	snprintf(out, cap, "%s", base);
	char *dot = strrchr(out, '.');
	if (dot && dot != out)
		*dot = '\0';
}

static uint32_t fnv1a_ci(const char *s)
{
	uint32_t h = 2166136261u;
	for (; s && *s; s++) {
		uint8_t c = (uint8_t)tolower((unsigned char)*s);
		h ^= c;
		h *= 16777619u;
	}
	return h;
}

static bool is_fatx_bad_char(unsigned char c)
{
	if (c < 0x20 || c >= 0x7F)
		return true;
	return (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' ||
	        c == '\\' || c == '|' || c == '?' || c == '*');
}

void metadata_make_cover_key(const char *track_path, char *out_stem, size_t cap)
{
	if (!out_stem || cap < 2)
		return;
	out_stem[0] = '\0';
	if (!track_path || !track_path[0])
		return;

	char raw[256];
	extract_track_stem(track_path, raw, sizeof(raw));
	if (!raw[0])
		return;

	size_t rlen = strlen(raw);
	bool clean_and_short = (rlen <= FATX_SAFE_STEM_MAX);
	if (clean_and_short) {
		for (size_t i = 0; i < rlen; i++) {
			if (is_fatx_bad_char((unsigned char)raw[i])) {
				clean_and_short = false;
				break;
			}
		}
	}
	if (clean_and_short) {
		snprintf(out_stem, cap, "%s", raw);
		return;
	}

	// Deterministic 36-char FATX-safe key: prefix (up to 27 safe ASCII chars) + '_' + 8-hex FNV-1a hash
	char prefix[28];
	size_t o = 0;
	for (size_t i = 0; i < rlen && o < 27; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (isalnum(c) || c == '-' || c == '_' || c == ' ')
			prefix[o++] = (c == ' ') ? '_' : (char)c;
	}
	while (o > 0 && prefix[o - 1] == '_')
		o--;
	prefix[o] = '\0';

	uint32_t h = fnv1a_ci(raw);
	if (prefix[0])
		snprintf(out_stem, cap, "%s_%08X", prefix, (unsigned)h);
	else
		snprintf(out_stem, cap, "capa_%08X", (unsigned)h);
}

static bool match_stem_ci(const char *filename, const char *target_stem)
{
	if (!filename || !target_stem || !target_stem[0] || !metadata_is_image_filename(filename))
		return false;
	const char *dot = strrchr(filename, '.');
	if (!dot)
		return false;
	size_t flen = (size_t)(dot - filename);
	size_t tlen = strlen(target_stem);
	if (flen != tlen)
		return false;
	for (size_t i = 0; i < flen; i++) {
		if (tolower((unsigned char)filename[i]) != tolower((unsigned char)target_stem[i]))
			return false;
	}
	return true;
}

static bool scan_dir_for_stem(TrackMetadata *meta, const char *dir_path, const char *stem)
{
	if (!dir_path || !dir_path[0] || !stem || !stem[0])
		return false;
	DIR *d = opendir(dir_path);
	if (!d)
		return false;
	bool found = false;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		if (match_stem_ci(de->d_name, stem)) {
			char full[512];
			size_t dl = strlen(dir_path);
			bool has_sep = (dl > 0 && (dir_path[dl - 1] == '/' || dir_path[dl - 1] == '\\'));
			snprintf(full, sizeof(full), "%s%s%s", dir_path, has_sep ? "" : "/", de->d_name);
			if (load_image_file_into_meta(meta, full)) {
				found = true;
				break;
			}
		}
	}
	closedir(d);
	return found;
}

static void try_track_custom_cover(TrackMetadata *meta, const char *track_path)
{
	if (!meta || !track_path || !track_path[0])
		return;
	char stem[256];
	char safe_key[64];
	extract_track_stem(track_path, stem, sizeof(stem));
	metadata_make_cover_key(track_path, safe_key, sizeof(safe_key));
	if (!stem[0])
		return;

	const char *slash = strrchr(track_path, '/');
	const char *bslash = strrchr(track_path, '\\');
	if (bslash && (!slash || bslash > slash))
		slash = bslash;

	if (slash) {
		char dir[512];
		size_t dl = (size_t)(slash - track_path) + 1;
		if (dl < sizeof(dir)) {
			memcpy(dir, track_path, dl);
			dir[dl] = '\0';
			if (scan_dir_for_stem(meta, dir, stem))
				return;
			if (safe_key[0] && strcasecmp(safe_key, stem) != 0 &&
			    scan_dir_for_stem(meta, dir, safe_key))
				return;
		}
	}

	char drive[64];
	extract_drive_root(track_path, drive, sizeof(drive));
	if (drive[0]) {
		char capas_dir[128];
		snprintf(capas_dir, sizeof(capas_dir), "%sCapas", drive);
		if (scan_dir_for_stem(meta, capas_dir, stem))
			return;
		if (safe_key[0] && strcasecmp(safe_key, stem) != 0 &&
		    scan_dir_for_stem(meta, capas_dir, safe_key))
			return;
	}
}

static void try_folder_cover(TrackMetadata *meta, const char *track_path)
{
	if (meta->has_art || !track_path)
		return;

	const char *slash = strrchr(track_path, '/');
	const char *bslash = strrchr(track_path, '\\');
	if (bslash && (!slash || bslash > slash))
		slash = bslash;
	if (!slash)
		return;

	size_t dir_len = (size_t)(slash - track_path) + 1;
	if (dir_len + 32 >= 512)
		return;

	char dir[512];
	memcpy(dir, track_path, dir_len);
	dir[dir_len] = '\0';

	bool is_subfolder = false;
	const char *colon = strchr(dir, ':');
	if (colon) {
		const char *after = colon + 1;
		while (*after == '/' || *after == '\\') after++;
		is_subfolder = (*after != '\0');
	} else {
		is_subfolder = (dir_len > 1);
	}

	static const char *const std_stems[] = {
		"capa", "cover", "folder", "front", "album", "art", "thumb",
	};
	char fallback_any[512] = { 0 };
	DIR *d = opendir(dir);
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.' || !metadata_is_image_filename(de->d_name))
				continue;
			bool is_std = false;
			for (size_t i = 0; i < sizeof(std_stems) / sizeof(std_stems[0]); i++) {
				if (match_stem_ci(de->d_name, std_stems[i])) {
					is_std = true;
					break;
				}
			}
			char full[512];
			snprintf(full, sizeof(full), "%s%s", dir, de->d_name);
			if (is_std) {
				if (load_image_file_into_meta(meta, full)) {
					closedir(d);
					return;
				}
			} else if (is_subfolder && fallback_any[0] == '\0') {
				snprintf(fallback_any, sizeof(fallback_any), "%s", full);
			}
		}
		closedir(d);
	}

	char drive[64];
	extract_drive_root(track_path, drive, sizeof(drive));
	if (drive[0]) {
		char capas_dir[128];
		snprintf(capas_dir, sizeof(capas_dir), "%sCapas", drive);
		if (meta->album[0] && scan_dir_for_stem(meta, capas_dir, meta->album))
			return;
		if (meta->artist[0] && strcmp(meta->artist, "Artista Desconhecido") != 0 &&
		    scan_dir_for_stem(meta, capas_dir, meta->artist))
			return;
	}

	if (fallback_any[0]) {
		load_image_file_into_meta(meta, fallback_any);
	}
}

static bool resolve_cover_destination(
	const char *track_path, const char *ext, bool for_whole_folder,
	char *dst_dir, size_t dir_cap, char *dst_stem, size_t stem_cap, char *dst_full, size_t full_cap)
{
	if (!track_path || !track_path[0] || !ext || ext[0] != '.')
		return false;

	if (for_whole_folder) {
		const char *slash = strrchr(track_path, '/');
		const char *bslash = strrchr(track_path, '\\');
		if (bslash && (!slash || bslash > slash))
			slash = bslash;
		if (!slash)
			return false;
		size_t dl = (size_t)(slash - track_path) + 1;
		if (dl + 16 >= full_cap || dl >= dir_cap)
			return false;
		memcpy(dst_dir, track_path, dl);
		dst_dir[dl] = '\0';
		snprintf(dst_stem, stem_cap, "capa");
		snprintf(dst_full, full_cap, "%scapa%s", dst_dir, ext);
		return true;
	}

	metadata_make_cover_key(track_path, dst_stem, stem_cap);
	if (!dst_stem[0])
		return false;

	char drive[64];
	extract_drive_root(track_path, drive, sizeof(drive));
	if (drive[0]) {
		snprintf(dst_dir, dir_cap, "%sCapas/", drive);
		char mk_dir[128];
		snprintf(mk_dir, sizeof(mk_dir), "%sCapas", drive);
		(void)mkdir(mk_dir, 0777);
		snprintf(dst_full, full_cap, "%s%s%s", dst_dir, dst_stem, ext);
		return true;
	}

	const char *slash = strrchr(track_path, '/');
	const char *bslash = strrchr(track_path, '\\');
	if (bslash && (!slash || bslash > slash))
		slash = bslash;
	if (!slash)
		return false;
	size_t dl = (size_t)(slash - track_path) + 1;
	if (dl >= dir_cap || dl + strlen(dst_stem) + strlen(ext) + 2 >= full_cap)
		return false;
	memcpy(dst_dir, track_path, dl);
	dst_dir[dl] = '\0';
	snprintf(dst_full, full_cap, "%s%s%s", dst_dir, dst_stem, ext);
	return true;
}

static void remove_old_cover_variants(const char *dst_dir, const char *dst_stem, const char *keep_a, const char *keep_b)
{
	static const char *const k_exts[] = { ".jpg", ".jpeg", ".png", ".bmp", ".gif" };
	for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); i++) {
		char oldp[512];
		snprintf(oldp, sizeof(oldp), "%s%s%s", dst_dir, dst_stem, k_exts[i]);
		if (keep_a && strcasecmp(oldp, keep_a) == 0)
			continue;
		if (keep_b && strcasecmp(oldp, keep_b) == 0)
			continue;
		(void)unlink(oldp);
	}
}

bool metadata_assign_cover_file(
	const char *src_image_path, const char *track_path, bool for_whole_folder,
	char *out_dst_path, size_t out_cap)
{
	if (!src_image_path || !src_image_path[0] || !track_path || !track_path[0])
		return false;
	const char *ext = strrchr(src_image_path, '.');
	if (!ext || !metadata_is_image_filename(src_image_path))
		return false;

	char dst[512], dst_dir[512], dst_stem[128];
	if (!resolve_cover_destination(
		track_path, ext, for_whole_folder,
		dst_dir, sizeof(dst_dir), dst_stem, sizeof(dst_stem), dst, sizeof(dst)))
		return false;

	remove_old_cover_variants(dst_dir, dst_stem, dst, src_image_path);

	if (strcasecmp(src_image_path, dst) == 0) {
		if (out_dst_path && out_cap > 0)
			snprintf(out_dst_path, out_cap, "%s", dst);
		return true;
	}

	int in_fd = open(src_image_path, O_RDONLY);
	if (in_fd < 0)
		return false;
	int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (out_fd < 0) {
		close(in_fd);
		return false;
	}

	uint8_t buf[32768];
	bool ok = true;
	for (;;) {
		ssize_t r = read(in_fd, buf, sizeof(buf));
		if (r == 0)
			break;
		if (r < 0) {
			if (errno == EINTR)
				continue;
			ok = false;
			break;
		}
		ssize_t off = 0;
		while (off < r) {
			ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
			if (w <= 0) {
				if (w < 0 && errno == EINTR)
					continue;
				ok = false;
				break;
			}
			off += w;
		}
		if (!ok)
			break;
	}
	close(out_fd);
	close(in_fd);

	if (ok && out_dst_path && out_cap > 0)
		snprintf(out_dst_path, out_cap, "%s", dst);
	return ok;
}

bool metadata_save_cover_bytes(
	const uint8_t *img_data, size_t img_len, const char *ext,
	const char *track_path, bool for_whole_folder,
	char *out_dst_path, size_t out_cap)
{
	if (!img_data || img_len < 64 || img_len > MAX_ART_BLOB_BYTES || !track_path || !track_path[0])
		return false;

	// Verify image header before saving anything to USB/HDD
	int w = 0, h = 0, comp = 0;
	if (!stbi_info_from_memory(img_data, (int)img_len, &w, &h, &comp) || w < 32 || h < 32)
		return false;

	const char *use_ext = (ext && ext[0] == '.') ? ext : ".jpg";
	char dst[512], dst_dir[512], dst_stem[128];
	if (!resolve_cover_destination(
		track_path, use_ext, for_whole_folder,
		dst_dir, sizeof(dst_dir), dst_stem, sizeof(dst_stem), dst, sizeof(dst)))
		return false;

	remove_old_cover_variants(dst_dir, dst_stem, dst, NULL);

	int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return false;

	size_t off = 0;
	bool ok = true;
	while (off < img_len) {
		size_t chunk = img_len - off;
		if (chunk > 32768)
			chunk = 32768;
		ssize_t wlen = write(fd, img_data + off, chunk);
		if (wlen <= 0) {
			if (wlen < 0 && errno == EINTR)
				continue;
			ok = false;
			break;
		}
		off += (size_t)wlen;
	}
	close(fd);
	if (!ok) {
		(void)unlink(dst);
		return false;
	}

	if (out_dst_path && out_cap > 0)
		snprintf(out_dst_path, out_cap, "%s", dst);
	return true;
}

// -----------------------------------------------------------------------------
// Smart filename / folder fallbacks for real-world untagged USB music files
// -----------------------------------------------------------------------------
static bool contains_ci(const char *hay, const char *needle)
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

static void extract_artist_from_filename(const char *path, char *out, size_t cap)
{
	if (!path || !out || cap < 2)
		return;
	const char *base = strrchr(path, '/');
	const char *b2 = strrchr(path, '\\');
	if (b2 && (!base || b2 > base))
		base = b2;
	base = base ? (base + 1) : path;

	char clean[META_TEXT_MAX];
	snprintf(clean, sizeof(clean), "%s", base);
	char *dot = strrchr(clean, '.');
	if (dot && dot != clean)
		*dot = '\0';

	char *p = clean;
	while (*p == ' ')
		p++;
	if (isdigit((unsigned char)p[0])) {
		char *q = p;
		while (isdigit((unsigned char)*q))
			q++;
		if (q - p <= 3 && (*q == '.' || *q == '-' || *q == '_' || *q == ' ')) {
			while (*q == '.' || *q == '-' || *q == '_' || *q == ' ')
				q++;
			if (*q)
				p = q;
		}
	}

	char *sep = strstr(p, " - ");
	if (sep && sep > p) {
		size_t alen = (size_t)(sep - p);
		if (alen >= cap)
			alen = cap - 1;
		memcpy(out, p, alen);
		out[alen] = '\0';
		for (char *c = out; *c; c++) {
			if (*c == '_')
				*c = ' ';
		}
		trim_spaces(out);
	}
}

static void infer_genre_from_path(const char *path, char *out, size_t cap)
{
	if (!path || !out || cap < 2 || out[0] != '\0')
		return;

	// Expanded pass: folded whole-word rules over full path (folders + filename).
	{
		char folded[META_TEXT_MAX * 2];
		fold_text(path, folded, sizeof(folded));
		const char *label = canonical_genre_label(folded);
		if (label) {
			snprintf(out, cap, "%s", label);
			return;
		}
	}

	const char *slash = strrchr(path, '/');
	const char *b2 = strrchr(path, '\\');
	if (b2 && (!slash || b2 > slash))
		slash = b2;
	if (!slash)
		return;

	char dir_part[256];
	size_t dlen = (size_t)(slash - path);
	if (dlen >= sizeof(dir_part))
		dlen = sizeof(dir_part) - 1;
	memcpy(dir_part, path, dlen);
	dir_part[dlen] = '\0';

	static const struct {
		const char *kw;
		const char *label;
	} map[] = {
		{ "sertanejo", "Sertanejo" },
		{ "modao", "Sertanejo" },
		{ "modão", "Sertanejo" },
		{ "funk", "Funk" },
		{ "pagode", "Pagode" },
		{ "samba", "Samba" },
		{ "forro", "Forró" },
		{ "forró", "Forró" },
		{ "piseiro", "Piseiro" },
		{ "arrocha", "Arrocha" },
		{ "brega", "Brega" },
		{ "axe", "Axé" },
		{ "axé", "Axé" },
		{ "mpb", "MPB" },
		{ "gospel", "Gospel" },
		{ "louvor", "Gospel" },
		{ "rock", "Rock" },
		{ "metal", "Metal" },
		{ "punk", "Punk" },
		{ "rap", "Rap" },
		{ "hip hop", "Hip-Hop" },
		{ "hip-hop", "Hip-Hop" },
		{ "hiphop", "Hip-Hop" },
		{ "trap", "Trap" },
		{ "eletronica", "Eletrônica" },
		{ "eletrônica", "Eletrônica" },
		{ "electronic", "Eletrônica" },
		{ "edm", "Eletrônica" },
		{ "house", "Eletrônica" },
		{ "techno", "Eletrônica" },
		{ "trance", "Eletrônica" },
		{ "reggae", "Reggae" },
		{ "pop", "Pop" },
		{ "jazz", "Jazz" },
		{ "blues", "Blues" },
		{ "classica", "Clássica" },
		{ "clássica", "Clássica" },
		{ "r&b", "R&B" },
		{ "soul", "Soul" },
		{ "country", "Country" },
		{ "reggaeton", "Latina" },
		{ "latina", "Latina" },
		{ "flashback", "Flashback" },
		{ "anos 80", "Flashback" },
		{ "anos 90", "Flashback" },
		{ "anos 70", "Flashback" },
		{ "lo-fi", "Lo-Fi" },
		{ "lofi", "Lo-Fi" },
		{ "acustico", "Acústico" },
		{ "acústico", "Acústico" },
		{ "romantic", "Românticas" },
		{ "romântic", "Românticas" },
		{ "treino", "Treino" },
		{ "academia", "Treino" },
	};

	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if (contains_ci(dir_part, map[i].kw)) {
			snprintf(out, cap, "%s", map[i].label);
			return;
		}
	}
}

// -----------------------------------------------------------------------------
// Ultra-fast tag-only peeker (NEVER reads/decodes album art!)
// -----------------------------------------------------------------------------
void metadata_infer_genre_from_path(const char *path, char *out, size_t cap)
{
	if (!out || cap < 2)
		return;
	out[0] = '\0';
	if (!path || !path[0])
		return;
	infer_genre_from_path(path, out, cap);
}

void metadata_genre_fallback_label(const char *path, char *out, size_t cap)
{
	if (!out || cap < 2)
		return;
	out[0] = '\0';
	if (!path || !path[0]) {
		snprintf(out, cap, "Sem Ritmo");
		return;
	}
	const char *slash = strrchr(path, '/');
	const char *b2 = strrchr(path, '\\');
	if (b2 && (!slash || b2 > slash))
		slash = b2;
	if (!slash || slash == path) {
		snprintf(out, cap, "Sem Ritmo");
		return;
	}
	size_t len = (size_t)(slash - path);
	// Nearest non-empty folder component above the file.
	while (len > 0) {
		while (len > 0 && (path[len - 1] == '/' || path[len - 1] == '\\'))
			len--;
		if (len == 0)
			break;
		size_t start = len;
		while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\')
			start--;
		size_t clen = len - start;
		if (clen > 0) {
			char folder[64];
			if (clen >= sizeof(folder))
				clen = sizeof(folder) - 1;
			memcpy(folder, path + start, clen);
			folder[clen] = '\0';
			trim_spaces(folder);
			if (folder[0] && strcmp(folder, ".") != 0 && strcmp(folder, "..") != 0) {
				snprintf(out, cap, "Sem Ritmo · %s", folder);
				return;
			}
		}
		len = start;
	}
	snprintf(out, cap, "Sem Ritmo");
}


static void peek_id3v2_fast(int fd, char *artist, size_t artist_cap, char *genre, size_t genre_cap)
{
	uint8_t hdr[10];
	if (lseek(fd, 0, SEEK_SET) < 0 || !read_exact(fd, hdr, 10))
		return;
	if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3')
		return;

	uint8_t ver = hdr[3];
	uint8_t flags = hdr[5];
	uint32_t tag_size = read_syncsafe32(hdr + 6);
	if (tag_size == 0 || tag_size > MAX_ID3_SCAN_BYTES)
		return;

	uint32_t pos = 0;
	if ((flags & 0x40u) && tag_size >= 4) {
		uint8_t eb[4];
		if (!read_exact(fd, eb, 4))
			return;
		uint32_t ext_size = (ver == 4) ? read_syncsafe32(eb) : read_be32(eb);
		uint32_t skip = (ver == 4) ? (ext_size > 4 ? ext_size - 4 : 0) : ext_size;
		if (skip > 0 && lseek(fd, (off_t)skip, SEEK_CUR) < 0)
			return;
		pos += 4 + skip;
	}

	uint8_t fbuf[256];
	int frames_visited = 0;
	while (pos < tag_size && frames_visited < 64) {
		frames_visited++;
		if (artist[0] && genre[0])
			return;

		if (ver == 2) {
			if (pos + 6 > tag_size)
				break;
			uint8_t fh[6];
			if (!read_exact(fd, fh, 6) || fh[0] == 0)
				break;
			uint32_t fsize = read_be24(fh + 3);
			pos += 6;
			if (fsize == 0)
				continue;
			if (pos + fsize > tag_size)
				break;

			bool want_artist = (memcmp(fh, "TP1", 3) == 0) || (memcmp(fh, "TP2", 3) == 0 && artist[0] == '\0');
			bool want_genre = (memcmp(fh, "TCO", 3) == 0) && genre[0] == '\0';
			if ((want_artist || want_genre) && fsize > 1 && fsize < sizeof(fbuf)) {
				if (!read_exact(fd, fbuf, fsize))
					break;
				if (want_artist)
					decode_id3_string(fbuf + 1, fsize - 1, fbuf[0], artist, artist_cap);
				else if (want_genre) {
					char raw_g[META_TEXT_MAX];
					decode_id3_string(fbuf + 1, fsize - 1, fbuf[0], raw_g, sizeof(raw_g));
					normalize_genre_string(raw_g, genre, genre_cap);
				}
			} else {
				if (lseek(fd, (off_t)fsize, SEEK_CUR) < 0)
					break;
			}
			pos += fsize;
		} else {
			if (pos + 10 > tag_size)
				break;
			uint8_t fh[10];
			if (!read_exact(fd, fh, 10) || fh[0] == 0)
				break;
			uint32_t fsize = (ver == 4) ? read_syncsafe32(fh + 4) : read_be32(fh + 4);
			pos += 10;
			if (fsize == 0)
				continue;
			if (pos + fsize > tag_size)
				break;

			bool want_artist = (memcmp(fh, "TPE1", 4) == 0) || (memcmp(fh, "TPE2", 4) == 0 && artist[0] == '\0');
			bool want_genre = (memcmp(fh, "TCON", 4) == 0) && genre[0] == '\0';
			if ((want_artist || want_genre) && fsize > 1 && fsize < sizeof(fbuf)) {
				if (!read_exact(fd, fbuf, fsize))
					break;
				if (want_artist)
					decode_id3_string(fbuf + 1, fsize - 1, fbuf[0], artist, artist_cap);
				else if (want_genre) {
					char raw_g[META_TEXT_MAX];
					decode_id3_string(fbuf + 1, fsize - 1, fbuf[0], raw_g, sizeof(raw_g));
					normalize_genre_string(raw_g, genre, genre_cap);
				}
			} else {
				if (lseek(fd, (off_t)fsize, SEEK_CUR) < 0)
					break;
			}
			pos += fsize;
		}
	}
}

static void peek_vorbis_comment_buf(const uint8_t *buf, size_t blen,
	char *artist, size_t artist_cap, char *genre, size_t genre_cap)
{
	if (blen < 8)
		return;
	size_t p = 0;
	uint32_t vlen = read_le32(buf + p);
	p += 4;
	if (p + vlen + 4 > blen)
		return;
	p += vlen;
	uint32_t count = read_le32(buf + p);
	p += 4;
	for (uint32_t c = 0; c < count && p + 4 <= blen; c++) {
		uint32_t clen = read_le32(buf + p);
		p += 4;
		if (p + clen > blen)
			break;
		const char *kv = (const char *)(buf + p);
		if (clen > 7 && strncasecmp_lit(kv, "ARTIST=", 7)) {
			size_t copy = clen - 7;
			if (copy >= artist_cap)
				copy = artist_cap - 1;
			memcpy(artist, kv + 7, copy);
			artist[copy] = '\0';
			trim_spaces(artist);
		} else if (clen > 12 && strncasecmp_lit(kv, "ALBUMARTIST=", 12) && artist[0] == '\0') {
			size_t copy = clen - 12;
			if (copy >= artist_cap)
				copy = artist_cap - 1;
			memcpy(artist, kv + 12, copy);
			artist[copy] = '\0';
			trim_spaces(artist);
		} else if (clen > 6 && strncasecmp_lit(kv, "GENRE=", 6) && genre[0] == '\0') {
			char raw_g[META_TEXT_MAX];
			size_t copy = clen - 6;
			if (copy >= sizeof(raw_g))
				copy = sizeof(raw_g) - 1;
			memcpy(raw_g, kv + 6, copy);
			raw_g[copy] = '\0';
			normalize_genre_string(raw_g, genre, genre_cap);
		}
		p += clen;
	}
}

static void peek_flac_fast(int fd, char *artist, size_t artist_cap, char *genre, size_t genre_cap)
{
	if (lseek(fd, 4, SEEK_SET) < 0)
		return;
	for (int blocks = 0; blocks < 32; blocks++) {
		uint8_t bh[4];
		if (!read_exact(fd, bh, 4))
			break;
		bool is_last = (bh[0] & 0x80u) != 0;
		uint8_t btype = bh[0] & 0x7Fu;
		uint32_t blen = read_be24(bh + 1);
		if (btype == 4 && blen > 8 && blen <= 32768) {
			uint8_t *buf = (uint8_t *)malloc(blen);
			if (buf && read_exact(fd, buf, blen))
				peek_vorbis_comment_buf(buf, blen, artist, artist_cap, genre, genre_cap);
			free(buf);
			return;
		} else {
			if (lseek(fd, (off_t)blen, SEEK_CUR) < 0)
				break;
		}
		if (is_last)
			break;
	}
}

static void peek_ogg_fast(int fd, char *artist, size_t artist_cap, char *genre, size_t genre_cap)
{
	uint8_t buf[8192];
	if (lseek(fd, 0, SEEK_SET) < 0)
		return;
	size_t n = read_up_to(fd, buf, sizeof(buf));
	if (n < 32)
		return;
	static const uint8_t sig[7] = { 0x03, 'v', 'o', 'r', 'b', 'i', 's' };
	for (size_t i = 0; i + 16 < n; i++) {
		if (buf[i] == 0x03 && memcmp(buf + i, sig, 7) == 0) {
			peek_vorbis_comment_buf(buf + i + 7, n - i - 7, artist, artist_cap, genre, genre_cap);
			return;
		}
	}
}

void metadata_peek_tags(const char *path, char *out_artist, size_t artist_cap, char *out_genre, size_t genre_cap)
{
	if (out_artist && artist_cap > 0)
		out_artist[0] = '\0';
	if (out_genre && genre_cap > 0)
		out_genre[0] = '\0';
	if (!path || !path[0])
		return;

	char artist[META_TEXT_MAX] = { 0 };
	char genre[META_TEXT_MAX] = { 0 };

	int fd = open(path, O_RDONLY);
	if (fd >= 0) {
		uint8_t sig[4] = { 0 };
		if (read_exact(fd, sig, 4)) {
			if (sig[0] == 'I' && sig[1] == 'D' && sig[2] == '3') {
				peek_id3v2_fast(fd, artist, sizeof(artist), genre, sizeof(genre));
			} else if (memcmp(sig, "fLaC", 4) == 0) {
				peek_flac_fast(fd, artist, sizeof(artist), genre, sizeof(genre));
			} else if (memcmp(sig, "OggS", 4) == 0) {
				peek_ogg_fast(fd, artist, sizeof(artist), genre, sizeof(genre));
			}

			if ((artist[0] == '\0' || genre[0] == '\0') &&
			    memcmp(sig, "fLaC", 4) != 0 && memcmp(sig, "OggS", 4) != 0 && memcmp(sig, "RIFF", 4) != 0) {
				off_t end = lseek(fd, 0, SEEK_END);
				if (end >= 128 && lseek(fd, end - 128, SEEK_SET) >= 0) {
					uint8_t tag[128];
					if (read_exact(fd, tag, 128) && tag[0] == 'T' && tag[1] == 'A' && tag[2] == 'G') {
						if (artist[0] == '\0')
							decode_id3_string(tag + 33, 30, 0, artist, sizeof(artist));
						if (genre[0] == '\0') {
							const char *g = id3v1_genre_name((int)tag[127]);
							if (g && !metadata_canonical_genre(g, genre, sizeof(genre)))
								snprintf(genre, sizeof(genre), "%s", g);
						}
					}
				}
			}
		}
		close(fd);
	}

	if (artist[0] == '\0')
		extract_artist_from_filename(path, artist, sizeof(artist));
	if (artist[0] == '\0')
		snprintf(artist, sizeof(artist), "Artista Desconhecido");

	if (genre[0] != '\0') {
		char canon[META_TEXT_MAX];
		if (metadata_canonical_genre(genre, canon, sizeof(canon)))
			snprintf(genre, sizeof(genre), "%s", canon);
		else
			genre[0] = '\0';
	}
	if (genre[0] == '\0')
		infer_genre_from_path(path, genre, sizeof(genre));
	if (genre[0] == '\0')
		metadata_genre_fallback_label(path, genre, sizeof(genre));

	if (out_artist && artist_cap > 0)
		snprintf(out_artist, artist_cap, "%s", artist);
	if (out_genre && genre_cap > 0)
		snprintf(out_genre, genre_cap, "%s", genre);
}

void metadata_init_default(TrackMetadata *meta, const char *path)
{
	memset(meta, 0, sizeof(*meta));
	meta->accent_r = 0.12f;
	meta->accent_g = 0.84f;
	meta->accent_b = 0.38f;

	if (!path || !path[0])
		return;

	const char *base = strrchr(path, '/');
	const char *b2 = strrchr(path, '\\');
	if (b2 && (!base || b2 > base))
		base = b2;
	base = base ? (base + 1) : path;

	snprintf(meta->title, sizeof(meta->title), "%s", base);
	char *dot = strrchr(meta->title, '.');
	if (dot && dot != meta->title)
		*dot = '\0';
	for (char *p = meta->title; *p; p++) {
		if (*p == '_')
			*p = ' ';
	}

	if (base > path + 1) {
		size_t end_idx = (size_t)(base - path) - 1;
		while (end_idx > 0 && (path[end_idx - 1] == '/' || path[end_idx - 1] == '\\'))
			end_idx--;
		size_t start_idx = end_idx;
		while (start_idx > 0 && path[start_idx - 1] != '/' && path[start_idx - 1] != '\\')
			start_idx--;
		size_t flen = end_idx - start_idx;
		if (flen > 0 && flen < sizeof(meta->album) - 1 && path[start_idx + flen - 1] != ':') {
			memcpy(meta->album, path + start_idx, flen);
			meta->album[flen] = '\0';
		}
	}
}

void metadata_free(TrackMetadata *meta)
{
	if (!meta)
		return;
	free(meta->art_argb);
	meta->art_argb = NULL;
	meta->has_art = false;
}

void metadata_load(TrackMetadata *meta, const char *path)
{
	metadata_free(meta);
	metadata_init_default(meta, path);
	if (!path || !path[0])
		return;

	// Priority 1: Explicit per-track custom or cached online cover in /Capas/ or next to track
	try_track_custom_cover(meta, path);

	// Priority 2: Embedded cover & tags inside the audio file (MP3 ID3v2/footer/APEv2/raw, FLAC, OGG)
	int fd = open(path, O_RDONLY);
	if (fd >= 0) {
		char default_title[META_TEXT_MAX];
		snprintf(default_title, sizeof(default_title), "%s", meta->title);

		uint8_t sig[4] = { 0 };
		if (read_exact(fd, sig, 4)) {
			if (memcmp(sig, "fLaC", 4) == 0) {
				parse_flac_blocks(meta, fd);
			} else if (memcmp(sig, "OggS", 4) != 0 && memcmp(sig, "RIFF", 4) != 0) {
				// MP3 (including files with leading junk before ID3, stacked ID3v2, 3DI footer, or APEv2)
				parse_id3v2(meta, fd);
				if ((strcmp(meta->title, default_title) == 0 && meta->artist[0] == '\0') ||
				    meta->genre[0] == '\0') {
					parse_id3v1(meta, fd);
				}
			}
		}
		close(fd);
	}

	if (meta->artist[0] == '\0')
		extract_artist_from_filename(path, meta->artist, sizeof(meta->artist));
	if (meta->artist[0] == '\0')
		snprintf(meta->artist, sizeof(meta->artist), "Artista Desconhecido");
	if (meta->genre[0] == '\0')
		infer_genre_from_path(path, meta->genre, sizeof(meta->genre));

	// Priority 3: Folder cover (capa/cover/folder/front/album/art/thumb.* or /Capas/<Album/Artist>.*)
	if (!meta->has_art)
		try_folder_cover(meta, path);
}

static void parse_id3v2_mem(TrackMetadata *meta, const uint8_t *data, size_t len)
{
	if (!meta || !data || len < 16)
		return;
	size_t off = 0;
	size_t probe_lim = len < 4096 ? len : 4096;
	bool found = false;
	for (size_t i = 0; i + 10 <= probe_lim; i++) {
		if (data[i] == 'I' && data[i + 1] == 'D' && data[i + 2] == '3' &&
		    data[i + 3] >= 2 && data[i + 3] <= 4 && data[i + 4] == 0) {
			off = i;
			found = true;
			break;
		}
	}
	if (!found)
		return;

	uint8_t ver = data[off + 3];
	uint8_t flags = data[off + 5];
	uint32_t declared = read_syncsafe32(data + off + 6);
	if (declared == 0 || declared > MAX_ID3_SCAN_BYTES)
		return;
	size_t avail = len - (off + 10);
	size_t tag_size = declared < avail ? declared : avail;
	if (tag_size < 6)
		return;

	const uint8_t *buf = data + off + 10;
	uint8_t *unsync_copy = NULL;
	if ((flags & 0x80u) && ver < 4) {
		unsync_copy = (uint8_t *)malloc(tag_size);
		if (unsync_copy) {
			tag_size = deunsync_copy(buf, tag_size, unsync_copy);
			buf = unsync_copy;
		}
	}

	bool has_front = false;
	size_t pos = 0;
	if ((flags & 0x40u) && pos + 4 <= tag_size) {
		if (ver == 4) {
			uint32_t ext = read_syncsafe32(buf + pos);
			if (ext >= 6 && pos + ext <= tag_size)
				pos += ext;
		} else {
			uint32_t ext = read_be32(buf + pos);
			if (pos + 4 + ext <= tag_size)
				pos += 4 + ext;
		}
	}

	while (pos < tag_size) {
		if (ver == 2) {
			if (pos + 6 > tag_size || buf[pos] == 0 || !is_valid_id3v22_frame_id(buf + pos))
				break;
			char fid[4] = { (char)buf[pos], (char)buf[pos + 1], (char)buf[pos + 2], '\0' };
			uint32_t fsize = read_be24(buf + pos + 3);
			pos += 6;
			if (fsize == 0)
				continue;
			if (pos + fsize > tag_size) {
				if (strcmp(fid, "PIC") == 0 && tag_size - pos > 8)
					fsize = (uint32_t)(tag_size - pos);
				else
					break;
			}
			const uint8_t *fdp = buf + pos;
			if (strcmp(fid, "TT2") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->title, sizeof(meta->title));
			else if ((strcmp(fid, "TP1") == 0 || (strcmp(fid, "TP2") == 0 && meta->artist[0] == '\0')) && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->artist, sizeof(meta->artist));
			else if (strcmp(fid, "TAL") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->album, sizeof(meta->album));
			else if (strcmp(fid, "TCO") == 0 && fsize > 1) {
				char raw_g[META_TEXT_MAX];
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], raw_g, sizeof(raw_g));
				normalize_genre_string(raw_g, meta->genre, sizeof(meta->genre));
			} else if (strcmp(fid, "PIC") == 0 && fsize > 6) {
				decode_apic_payload(meta, fdp, fsize, true, &has_front);
			}
			pos += fsize;
		} else {
			if (pos + 10 > tag_size || buf[pos] == 0 || !is_valid_id3_frame_id(buf + pos))
				break;
			char fid[5] = { (char)buf[pos], (char)buf[pos + 1], (char)buf[pos + 2], (char)buf[pos + 3], '\0' };
			uint32_t ss_size = read_syncsafe32(buf + pos + 4);
			uint32_t be_size = read_be32(buf + pos + 4);
			uint32_t fsize = (ver == 4) ? ss_size : be_size;
			if (ss_size != be_size) {
				bool ss_ok = (ss_size > 0 && frame_lands_cleanly(buf, tag_size, pos + 10 + ss_size, false));
				bool be_ok = (be_size > 0 && frame_lands_cleanly(buf, tag_size, pos + 10 + be_size, false));
				if (ver == 4 && !ss_ok && be_ok)
					fsize = be_size;
				else if (ver == 3 && !be_ok && ss_ok)
					fsize = ss_size;
			}
			pos += 10;
			if (fsize == 0)
				continue;
			if (pos + fsize > tag_size) {
				if (strcmp(fid, "APIC") == 0 && tag_size - pos > 12)
					fsize = (uint32_t)(tag_size - pos);
				else
					break;
			}
			const uint8_t *fdp = buf + pos;
			if (strcmp(fid, "TIT2") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->title, sizeof(meta->title));
			else if ((strcmp(fid, "TPE1") == 0 || (strcmp(fid, "TPE2") == 0 && meta->artist[0] == '\0')) && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->artist, sizeof(meta->artist));
			else if (strcmp(fid, "TALB") == 0 && fsize > 1)
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], meta->album, sizeof(meta->album));
			else if (strcmp(fid, "TCON") == 0 && fsize > 1) {
				char raw_g[META_TEXT_MAX];
				decode_id3_string(fdp + 1, fsize - 1, fdp[0], raw_g, sizeof(raw_g));
				normalize_genre_string(raw_g, meta->genre, sizeof(meta->genre));
			} else if (strcmp(fid, "APIC") == 0 && fsize > 8) {
				decode_apic_payload(meta, fdp, fsize, false, &has_front);
			}
			pos += fsize;
		}
	}

	if (!meta->has_art && tag_size > 32)
		scan_buffer_for_best_image(meta, buf, tag_size);

	free(unsync_copy);
}

static void parse_flac_mem(TrackMetadata *meta, const uint8_t *data, size_t len)
{
	if (!meta || !data || len < 8 || memcmp(data, "fLaC", 4) != 0)
		return;
	size_t pos = 4;
	for (int blk = 0; blk < 64 && pos + 4 <= len; blk++) {
		bool is_last = (data[pos] & 0x80u) != 0;
		uint8_t btype = data[pos] & 0x7Fu;
		uint32_t blen = read_be24(data + pos + 1);
		pos += 4;
		if (pos + blen > len)
			break;
		if (btype == 4 && blen > 8) {
			size_t p = 0;
			const uint8_t *b = data + pos;
			uint32_t vlen = read_le32(b + p);
			p += 4;
			if (p + vlen + 4 <= blen) {
				p += vlen;
				uint32_t count = read_le32(b + p);
				p += 4;
				for (uint32_t c = 0; c < count && p + 4 <= blen; c++) {
					uint32_t clen = read_le32(b + p);
					p += 4;
					if (p + clen > blen)
						break;
					apply_vorbis_kv(meta, (const char *)(b + p), clen);
					p += clen;
				}
			}
		} else if (btype == 6 && blen > 32 && !meta->has_art) {
			decode_flac_picture_block(meta, data + pos, blen);
		}
		pos += blen;
		if (is_last)
			break;
	}
}

void metadata_load_memory(TrackMetadata *meta, const uint8_t *data, size_t len, const char *display_name)
{
	metadata_free(meta);
	metadata_init_default(meta, display_name ? display_name : "Áudio do Celular");
	if (data && len >= 16) {
		if (memcmp(data, "fLaC", 4) == 0) {
			parse_flac_mem(meta, data, len);
		} else if (memcmp(data, "OggS", 4) != 0 && memcmp(data, "RIFF", 4) != 0) {
			parse_id3v2_mem(meta, data, len);
			if (len >= 128 && memcmp(data + len - 128, "TAG", 3) == 0) {
				const uint8_t *tag = data + len - 128;
				char tmp[64];
				if (meta->artist[0] == '\0') {
					decode_id3_string(tag + 33, 30, 0, tmp, sizeof(tmp));
					if (tmp[0])
						snprintf(meta->artist, sizeof(meta->artist), "%s", tmp);
				}
				if (meta->album[0] == '\0') {
					decode_id3_string(tag + 63, 30, 0, tmp, sizeof(tmp));
					if (tmp[0])
						snprintf(meta->album, sizeof(meta->album), "%s", tmp);
				}
				if (meta->genre[0] == '\0') {
					const char *g = id3v1_genre_name((int)tag[127]);
					if (g)
						snprintf(meta->genre, sizeof(meta->genre), "%s", g);
				}
			}
		}
	}
	if (meta->artist[0] == '\0' && display_name && display_name[0])
		extract_artist_from_filename(display_name, meta->artist, sizeof(meta->artist));
	if (meta->artist[0] == '\0')
		snprintf(meta->artist, sizeof(meta->artist), "Transmitido do Celular (Wi-Fi)");
	if (meta->album[0] == '\0')
		snprintf(meta->album, sizeof(meta->album), "Celestrino Cast");
}

bool metadata_reload_cover(TrackMetadata *meta, const char *track_path)
{
	if (!meta || !track_path || !track_path[0])
		return false;
	char title[META_TEXT_MAX], artist[META_TEXT_MAX], album[META_TEXT_MAX], genre[META_TEXT_MAX];
	snprintf(title, sizeof(title), "%s", meta->title);
	snprintf(artist, sizeof(artist), "%s", meta->artist);
	snprintf(album, sizeof(album), "%s", meta->album);
	snprintf(genre, sizeof(genre), "%s", meta->genre);

	metadata_load(meta, track_path);

	if (title[0] && (!meta->title[0] || strcmp(meta->title, title) != 0))
		snprintf(meta->title, sizeof(meta->title), "%s", title);
	if (artist[0] && strcmp(meta->artist, "Artista Desconhecido") == 0)
		snprintf(meta->artist, sizeof(meta->artist), "%s", artist);
	if (album[0] && !meta->album[0])
		snprintf(meta->album, sizeof(meta->album), "%s", album);
	if (genre[0] && !meta->genre[0])
		snprintf(meta->genre, sizeof(meta->genre), "%s", genre);
	return meta->has_art;
}
