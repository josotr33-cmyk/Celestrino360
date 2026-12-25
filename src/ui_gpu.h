#ifndef WAVE360_UI_GPU_H
#define WAVE360_UI_GPU_H

#include "audio_engine.h"
#include "browser.h"
#include "cover_net.h"
#include "ftp_server.h"
#include "lyrics.h"
#include "qrcode.h"
#include "web_cast.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	UI_VISIBLE_ROWS = 10,
	UI_MODAL_VISIBLE_ROWS = 6,
	UI_COVER_VISIBLE_ROWS = 7,
	UI_MAX_COVERS = 128,
};

typedef enum {
	UI_MODAL_NONE = 0,
	UI_MODAL_ADD_PLAYLIST = 1,
	UI_MODAL_CONFIRM_DELETE = 2,
	UI_MODAL_FTP_GUIDE = 3,
	UI_MODAL_COVER_PICKER = 4,
	UI_MODAL_CONFIRM_DUPLICATE = 5,
	UI_MODAL_ONLINE_COVER = 6,
	UI_MODAL_PHONE_QR = 7,
	UI_MODAL_KARAOKE = 8,
} UiModalMode;

typedef enum {
	UI_LAYOUT_CLASSIC = 0,   // Fundo escuro reativo + Capa grande 276x276
	UI_LAYOUT_WALLPAPER = 1, // Capa da música como papel de parede suave + painéis translúcidos
	UI_LAYOUT_HIGHLIGHT = 2, // Capa de fundo viva + Capa gigante 304x304 em destaque
	UI_LAYOUT_KARAOKE = 3,   // Capa menor + fundo vivo: palco pensado p/ a tela do Karaokê
	UI_LAYOUT_COMPACT = 4,   // Compacto: capa menor, espectro/progresso maiores, painéis sólidos
	UI_LAYOUT_GIANT = 5,     // Capa gigante 360x360 + fundo vivo, lista continua visível
	UI_LAYOUT_COUNT = 6,
} UiLayoutMode;

typedef struct {
	char name[96];       // Display filename, e.g. "album_rock.jpg"
	char source[24];     // Badge source, e.g. "Capas", "Pasta", "Raiz"
	char full_path[512]; // Native xsdk path
} UiCoverCandidate;

typedef struct {
	bool shuffle;
	int repeat_mode; // 0 = Off, 1 = Repetir Tudo, 2 = Repetir Faixa
	UiLayoutMode layout_mode;
	float time_sec;
	float vinyl_angle;
	char toast_text[112];
	float toast_timer; // seconds remaining (0 = hidden)
	int lang; // 0 = PT (default), 1 = EN (v1.6.6)
	float heat_sec; // intense-use seconds accumulated (v1.6.6 thermal estimate)
	int heat_level; // 0 normal, 1 warming, 2 critical (v1.6.6)

	// Live FTP status snapshot for header badge and FTP guide modal
	FtpSnapshot ftp;

	// Live Wi-Fi Web Cast & UPnP/DLNA snapshot + pre-encoded QR Code
	WebCastSnapshot web_cast;
	QrCode qr_code;
	bool qr_valid;
	char qr_encoded_url[64];

	// Live Online Cover downloader snapshot + auto-fetch toggle
	CoverNetSnapshot cover_net;
	bool auto_online_cover;

	// Live Karaoke lyrics snapshot & UI flags
	LyricsSnapshot lyrics;
	bool karaoke_show_guide;
	int karaoke_manual_line;

	// Floating modal state (Playlist picker / Delete confirmation / FTP & Capas / Cover picker)
	UiModalMode modal_mode;
	int modal_cursor;
	int modal_scroll;
	char modal_target_label[128]; // Displayed subtitle inside modal
	int modal_delete_pl_idx;      // Target playlist index for UI_MODAL_CONFIRM_DELETE
	int modal_pl_scope_count;     // 1..3 scope pills in UI_MODAL_ADD_PLAYLIST
	int modal_pl_scope_idx;       // Active scope pill index
	char modal_pl_scope_labels[3][36];
	int modal_dup_count;          // Duplicate track count for UI_MODAL_CONFIRM_DUPLICATE
	int modal_dup_total;          // Total candidate tracks for UI_MODAL_CONFIRM_DUPLICATE
	char modal_dup_pl_name[64];   // Destination playlist name for UI_MODAL_CONFIRM_DUPLICATE

	// Cover picker state (allocated by main)
	UiCoverCandidate *covers;
	int cover_count;
	char cover_target_path[512];  // Native path of target song
	char cover_target_title[128]; // Friendly title of target song
} UiAppState;

typedef struct UiGpu UiGpu;

UiGpu *ui_gpu_open(uint32_t *out_width, uint32_t *out_height);
void ui_gpu_close(UiGpu *ui);

// Upload a fresh 256x256 0xAARRGGBB album cover into the GPU texture
void ui_gpu_upload_art(UiGpu *ui, const uint32_t *argb_256x256);

// Draw one full 720p frame and queue it for vblank presentation
bool ui_gpu_render_frame(UiGpu *ui, const Browser *browser, const AudioSnapshot *audio, const UiAppState *app);

// Human-readable Brazilian Portuguese label for a layout mode
const char *ui_layout_mode_label(UiLayoutMode mode);

// v1.6.6: UI language (0=PT default, 1=EN). g_ui_lang lives in ui_gpu.c.
void ui_set_language(int lang);
int ui_get_language(void);
const char *ui_t(const char *pt, const char *en);
const char *ui_eq_name(int preset);
const char *ui_view_label(int view_mode);
const char *ui_drive_display(const char *label);

#ifdef __cplusplus
}
#endif

#endif
