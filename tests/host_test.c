#include "../src/audio_engine.h"
#include "../src/browser.h"
#include "../src/fast_io.h"
#include "../src/metadata.h"
#include "../src/playlists.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static void write_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
	p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void generate_test_wav(const char *path, uint32_t sample_rate, double freq_hz, double duration_sec)
{
	uint32_t frames = (uint32_t)(sample_rate * duration_sec);
	uint32_t data_bytes = frames * 2 * 2;
	FILE *f = fopen(path, "wb");
	assert(f != NULL);

	uint8_t hdr[44];
	memcpy(hdr + 0, "RIFF", 4);
	write_le32(hdr + 4, 36 + data_bytes);
	memcpy(hdr + 8, "WAVE", 4);
	memcpy(hdr + 12, "fmt ", 4);
	write_le32(hdr + 16, 16);
	write_le16(hdr + 20, 1); // PCM
	write_le16(hdr + 22, 2); // stereo
	write_le32(hdr + 24, sample_rate);
	write_le32(hdr + 28, sample_rate * 4);
	write_le16(hdr + 32, 4);
	write_le16(hdr + 34, 16);
	memcpy(hdr + 36, "data", 4);
	write_le32(hdr + 40, data_bytes);
	fwrite(hdr, 1, 44, f);

	for (uint32_t i = 0; i < frames; i++) {
		double s = sin(2.0 * 3.14159265358979323846 * freq_hz * (double)i / (double)sample_rate) * 0.65;
		int16_t pcm = (int16_t)(s * 32767.0);
		uint8_t sample[4];
		write_le16(sample, (uint16_t)pcm);
		write_le16(sample + 2, (uint16_t)pcm);
		fwrite(sample, 1, 4, f);
	}
	fclose(f);
}

static void generate_id3_mp3(
	const char *path, const char *title, const char *artist, const char *genre_tcon,
	const uint8_t *bmp, size_t bmp_size)
{
	FILE *mf = fopen(path, "wb");
	assert(mf != NULL);

	size_t f1_sz = 1 + strlen(title);
	size_t f2_sz = 1 + strlen(artist);
	size_t f_gen_sz = genre_tcon ? (1 + strlen(genre_tcon)) : 0;
	const char *mime = "image/bmp";
	size_t f3_sz = bmp ? (1 + strlen(mime) + 1 + 1 + 1 + bmp_size) : 0;

	size_t total_tag = (10 + f1_sz) + (10 + f2_sz) + (genre_tcon ? (10 + f_gen_sz) : 0) + (bmp ? (10 + f3_sz) : 0);
	uint8_t id3_hdr[10] = {
		'I', 'D', '3', 3, 0, 0,
		(uint8_t)((total_tag >> 21) & 0x7F),
		(uint8_t)((total_tag >> 14) & 0x7F),
		(uint8_t)((total_tag >> 7) & 0x7F),
		(uint8_t)(total_tag & 0x7F),
	};
	fwrite(id3_hdr, 1, 10, mf);

	uint8_t enc3 = 3;
	uint8_t fh1[10] = { 'T', 'I', 'T', '2', 0, 0, (uint8_t)(f1_sz >> 8), (uint8_t)f1_sz, 0, 0 };
	fwrite(fh1, 1, 10, mf);
	fwrite(&enc3, 1, 1, mf);
	fwrite(title, 1, strlen(title), mf);

	uint8_t fh2[10] = { 'T', 'P', 'E', '1', 0, 0, (uint8_t)(f2_sz >> 8), (uint8_t)f2_sz, 0, 0 };
	fwrite(fh2, 1, 10, mf);
	fwrite(&enc3, 1, 1, mf);
	fwrite(artist, 1, strlen(artist), mf);

	if (genre_tcon) {
		uint8_t fhg[10] = { 'T', 'C', 'O', 'N', 0, 0, (uint8_t)(f_gen_sz >> 8), (uint8_t)f_gen_sz, 0, 0 };
		fwrite(fhg, 1, 10, mf);
		fwrite(&enc3, 1, 1, mf);
		fwrite(genre_tcon, 1, strlen(genre_tcon), mf);
	}

	if (bmp) {
		uint8_t fh3[10] = { 'A', 'P', 'I', 'C', 0, 0, (uint8_t)(f3_sz >> 8), (uint8_t)f3_sz, 0, 0 };
		fwrite(fh3, 1, 10, mf);
		uint8_t enc0 = 0, ptype = 3, nul = 0;
		fwrite(&enc0, 1, 1, mf);
		fwrite(mime, 1, strlen(mime) + 1, mf);
		fwrite(&ptype, 1, 1, mf);
		fwrite(&nul, 1, 1, mf);
		fwrite(bmp, 1, bmp_size, mf);
	}
	fclose(mf);
}

static void test_fast_io(void)
{
	const char *p = "/tmp/wave360_test_io.bin";
	FILE *f = fopen(p, "wb");
	assert(f != NULL);
	const size_t total = 600 * 1024;
	uint8_t *orig = (uint8_t *)malloc(total);
	for (size_t i = 0; i < total; i++)
		orig[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
	fwrite(orig, 1, total, f);
	fclose(f);

	FastFile ff;
	assert(fast_file_open(&ff, p));
	assert(fast_file_size(&ff) == total);

	uint8_t chunk[1000];
	assert(fast_file_read(&ff, chunk, 1000) == 1000);
	assert(memcmp(chunk, orig, 1000) == 0);

	assert(fast_file_seek(&ff, 123, SEEK_SET));
	assert(fast_file_tell(&ff) == 123);
	assert(fast_file_read(&ff, chunk, 500) == 500);
	assert(memcmp(chunk, orig + 123, 500) == 0);

	assert(fast_file_seek(&ff, -200, SEEK_END));
	assert(fast_file_read(&ff, chunk, 500) == 200);
	assert(memcmp(chunk, orig + total - 200, 200) == 0);

	fast_file_close(&ff);
	free(orig);
	printf("[PASS] test_fast_io (256 KB read-ahead + seeks)\n");
}

static void test_browser_metadata_and_v11(void)
{
	// Clean any old cache / playlists from previous runs
	unlink("/tmp/wave360_usb/Wave360_Cache.tsv");
	unlink("/tmp/wave360_usb/Wave360_Playlists/Favoritas.m3u8");
	unlink("/tmp/wave360_usb/Wave360_Playlists/Churrasco.m3u8");

	mkdir("/tmp/wave360_usb", 0755);
	mkdir("/tmp/wave360_usb/Rock", 0755);
	mkdir("/tmp/wave360_usb/Sertanejo", 0755);

	generate_test_wav("/tmp/wave360_usb/01_Teste_44k.wav", 44100, 440.0, 1.5);
	generate_test_wav("/tmp/wave360_usb/Rock/Legiao Urbana - Tempo Perdido.WAV", 48000, 880.0, 1.0);
	generate_test_wav("/tmp/wave360_usb/Sertanejo/Jorge e Mateus - Flor.wav", 22050, 110.0, 1.0);

	uint8_t bmp[54 + 4 * 12];
	memset(bmp, 0, sizeof(bmp));
	bmp[0] = 'B'; bmp[1] = 'M';
	write_le32(bmp + 2, sizeof(bmp));
	write_le32(bmp + 10, 54);
	write_le32(bmp + 14, 40);
	write_le32(bmp + 18, 4);
	write_le32(bmp + 22, 4);
	write_le16(bmp + 26, 1);
	write_le16(bmp + 28, 24);
	for (int i = 0; i < 16; i++) {
		bmp[54 + i * 3 + 0] = 240;
		bmp[54 + i * 3 + 1] = 80;
		bmp[54 + i * 3 + 2] = 220;
	}

	const char *id3_path = "/tmp/wave360_usb/id3_test.mp3";
	generate_id3_mp3(id3_path, "Música Eletrônica", "João da Silva", "(52)Eletrônica", bmp, sizeof(bmp));

	const char *id3_num_path = "/tmp/wave360_usb/Rock/id3_rock.mp3";
	generate_id3_mp3(id3_num_path, "Que País é Este", "Legiao Urbana", "(17)", NULL, 0);

	TrackMetadata meta;
	memset(&meta, 0, sizeof(meta));
	metadata_load(&meta, id3_path);
	assert(strcmp(meta.title, "Música Eletrônica") == 0);
	assert(strcmp(meta.artist, "João da Silva") == 0);
	assert(strcmp(meta.genre, "Eletrônica") == 0);
	assert(meta.has_art);
	assert(meta.art_argb != NULL);
	assert(meta.accent_r > 0.6f && meta.accent_b > 0.6f);
	metadata_free(&meta);

	// Test fast metadata_peek_tags (ID3v2 numeric genre (17) -> Rock, plus filename/folder fallback)
	char a_buf[96], g_buf[64];
	metadata_peek_tags(id3_num_path, a_buf, sizeof(a_buf), g_buf, sizeof(g_buf));
	assert(strcmp(a_buf, "Legiao Urbana") == 0);
	assert(strcmp(g_buf, "Rock") == 0);

	metadata_peek_tags("/tmp/wave360_usb/Sertanejo/Jorge e Mateus - Flor.wav", a_buf, sizeof(a_buf), g_buf, sizeof(g_buf));
	assert(strcmp(a_buf, "Jorge e Mateus") == 0);
	assert(strcmp(g_buf, "Sertanejo") == 0);
	printf("[PASS] test_metadata (ID3v2 genre/TCON, numeric ID3v1 table, smart Artist-Title & Folder fallbacks)\n");

	// Test Browser v1.1: Folders -> All Songs -> Artists -> Ritmos -> Wave360_Cache.tsv -> Playlists
	Browser b;
	browser_init(&b);
	browser_set_custom_drive(&b, "/tmp/wave360_usb", "USB 1");
	int cnt = 0;
	const BrowserEntry *items = browser_items(&b, &cnt);
	assert(cnt == 4); // Rock, Sertanejo folders + 01_Teste_44k.wav + id3_test.mp3
	assert(items[0].kind == ENTRY_DIR && strcmp(items[0].name, "Rock") == 0);
	assert(items[1].kind == ENTRY_DIR && strcmp(items[1].name, "Sertanejo") == 0);

	// Enter Artists tab -> runs scan + incremental tagging + writes Wave360_Cache.tsv
	browser_set_view_mode(&b, VIEW_ARTISTS);
	while (browser_is_indexing(&b, NULL, NULL))
		browser_step(&b, 8, 2);

	items = browser_items(&b, &cnt);
	assert(cnt == 4); // João da Silva (1), Jorge e Mateus (1), Legiao Urbana (2), Artista Desconhecido (1)
	int legiao_idx = -1;
	for (int i = 0; i < cnt; i++) {
		assert(items[i].kind == ENTRY_ARTIST);
		if (strcmp(items[i].name, "Legiao Urbana") == 0) {
			legiao_idx = i;
			assert(items[i].item_count == 2);
		}
	}
	assert(legiao_idx >= 0);

	// Drill into Legiao Urbana artist and verify 2 tracks
	browser_set_cursor(&b, legiao_idx, 10);
	assert(browser_enter_selected(&b));
	items = browser_items(&b, &cnt);
	assert(cnt == 2);
	assert(items[0].kind == ENTRY_TRACK && items[1].kind == ENTRY_TRACK);

	// Capture play queue, switch to Ritmos tab, verify playback queue continues across tabs!
	browser_capture_play_queue(&b);
	browser_set_view_mode(&b, VIEW_GENRES);
	items = browser_items(&b, &cnt);
	assert(cnt >= 3); // Eletrônica, Rock (2), Sertanejo (1), Outros (1)
	int rock_idx = -1;
	for (int i = 0; i < cnt; i++) {
		if (strcmp(items[i].name, "Rock") == 0) {
			rock_idx = i;
			assert(items[i].item_count == 2);
		}
	}
	assert(rock_idx >= 0);

	uint32_t rng = 12345u;
	const char *next_q = browser_pick_next_path(&b, b.queue.paths[0], false, 1, 1, &rng);
	assert(next_q != NULL && strcmp(next_q, b.queue.paths[1]) == 0);

	// Verify Wave360_Cache.tsv exists and accelerates a fresh Browser instance to 0 uncached peeks
	struct stat cst;
	assert(stat("/tmp/wave360_usb/Wave360_Cache.tsv", &cst) == 0 && cst.st_size > 20);

	// Test persistent .m3u8 Playlists + batch add from Rhythm group + track removal + reload + delete
	int pl_fav = playlists_create(&b.playlists, "Favoritas");
	assert(pl_fav >= 0);
	assert(playlists_add_track(&b.playlists, pl_fav, id3_path) == 1);
	assert(playlists_add_track(&b.playlists, pl_fav, id3_path) == 0); // duplicate rejected

	const char *rock_paths[16];
	int rock_n = browser_collect_group_tracks(&b, ENTRY_GENRE, "Rock", rock_paths, 16);
	assert(rock_n == 2);
	int pl_ch = playlists_create(&b.playlists, "Churrasco");
	assert(pl_ch >= 0);
	assert(playlists_add_tracks_batch(&b.playlists, pl_ch, rock_paths, rock_n) == 2);
	assert(playlists_remove_track(&b.playlists, pl_ch, 0));
	assert(b.playlists.lists[pl_ch].track_count == 1);

	browser_set_view_mode(&b, VIEW_PLAYLISTS);
	items = browser_items(&b, &cnt);
	assert(cnt == 3); // "+ Nova Playlist" + Churrasco + Favoritas
	assert(items[0].kind == ENTRY_NEW_PLAYLIST);
	assert(items[1].kind == ENTRY_PLAYLIST);

	browser_shutdown(&b);

	// Fresh Browser instance verifies both Wave360_Cache.tsv and .m3u8 playlists reload from disk
	Browser b2;
	browser_init(&b2);
	browser_set_custom_drive(&b2, "/tmp/wave360_usb", "USB 1");
	assert(b2.playlists.count == 2);
	int fav2 = playlists_find(&b2.playlists, "Favoritas");
	assert(fav2 >= 0 && b2.playlists.lists[fav2].track_count == 1);
	assert(playlists_delete(&b2.playlists, fav2));
	assert(b2.playlists.count == 1);

	browser_set_view_mode(&b2, VIEW_ARTISTS);
	while (b2.scanner.active)
		browser_step(&b2, 16, 0);
	// One tag step loads Wave360_Cache.tsv and immediately completes all 5 tracks without re-peeking!
	browser_step(&b2, 0, 1);
	assert(b2.tag_index.cache_loaded && b2.tag_index.tagged_count == b2.scanner.count);
	browser_shutdown(&b2);

	printf("[PASS] test_v11_library_and_playlists (Artists, Ritmos, Wave360_Cache.tsv, .m3u8 Playlists, Queue)\n");
}

static void test_audio_engine(void)
{
	AudioEngine *eng = audio_engine_create();
	assert(eng != NULL);

	assert(audio_engine_host_open_sync(eng, "/tmp/wave360_usb/01_Teste_44k.wav"));
	for (int i = 0; i < 16; i++)
		audio_engine_host_decode_step(eng);

	float l[256], r[256];
	for (int eq = 0; eq < AUDIO_EQ_PRESET_COUNT; eq++) {
		audio_engine_set_eq_preset(eng, eq);
		for (int f = 0; f < 10; f++) {
			size_t n = audio_engine_host_pull_frame(eng, l, r);
			assert(n == 256);
			for (int s = 0; s < 256; s++) {
				assert(isfinite(l[s]) && isfinite(r[s]));
				assert(fabsf(l[s]) <= 1.25f && fabsf(r[s]) <= 1.25f);
			}
		}
	}

	AudioSnapshot snap;
	audio_engine_get_snapshot(eng, &snap);
	assert(snap.state == AUDIO_STATE_PLAYING);
	assert(snap.sample_rate == 44100);
	assert(snap.buffer_fill_pct > 0);

	int peak_band = 0;
	float peak_val = 0.0f;
	for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
		if (snap.spectrum[b] > peak_val) {
			peak_val = snap.spectrum[b];
			peak_band = b;
		}
	}
	printf("[PASS] test_audio_engine (44.1->48 kHz resampler, 5 EQ presets, 24-band spectrum peak band=%d val=%.2f)\n",
		peak_band, peak_val);
	assert(peak_val > 0.25f && peak_band >= 6 && peak_band <= 10);

	audio_engine_destroy(eng);
}

int main(void)
{
	test_fast_io();
	test_browser_metadata_and_v11();
	test_audio_engine();
	printf("ALL WAVE360 v1.1 HOST TESTS PASSED!\n");
	return 0;
}
