#include "ui_gpu.h"
#include "ui_font.h"
#include "../build/wave360_shaders.h"

#include "xsdk/display.h"
#include "xsdk/gpu.h"
#include "xsdk/present.h"
#include "xsdk/shader.h"
#include "xsdk/texture.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum {
	UI_MAX_QUADS = 2200,
	UI_VERTS_PER_QUAD = 6,
	UI_FLOATS_PER_VERT = 12, // pos(2) + color(4) + local(2) + rect(4)
	UI_STRIDE_BYTES = UI_FLOATS_PER_VERT * 4,
	UI_SLOT_VERTS = UI_MAX_QUADS * UI_VERTS_PER_QUAD,
	UI_SLOT_BYTES = UI_SLOT_VERTS * UI_STRIDE_BYTES,
	UI_RING_SLOTS = 2,
	STATIC_QUAD_FLOATS = 4 * 4, // 4 verts * (pos2 + uv2)
	STATIC_QUAD_BYTES = STATIC_QUAD_FLOATS * 4,
};

struct UiGpu {
	uint32_t width;
	uint32_t height;

	XsdkShader bg_vs;
	XsdkShader bg_ps;
	XsdkShader ui_vs;
	XsdkShader ui_ps;
	XsdkShader art_vs;
	XsdkShader art_ps;

	XsdkBlendState blend_alpha;
	XsdkBlendState blend_opaque;
	XsdkDepthStencilState depth_off;
	XsdkRasterState raster_none;

	XsdkTexture art_tex;
	XsdkSamplerState art_sampler;
	bool art_ready;

	UiFont *font;

	// One GPU allocation holding static quads + 2 fenced UI vertex ring slots
	volatile uint32_t *gpu_mem;
	uint32_t gpu_mem_addr;
	uint32_t bg_quad_addr;
	uint32_t art_quad_addr;
	uint32_t art_quad_big_addr;
	uint32_t art_quad_small_addr;
	uint32_t art_quad_giant_addr;
	uint32_t slot_addr[UI_RING_SLOTS];
	volatile uint32_t *slot_ptr[UI_RING_SLOTS];
	uint32_t slot_fence[UI_RING_SLOTS];
	bool slot_has_fence[UI_RING_SLOTS];
	uint32_t frame_idx;

	// CPU-side staging for current frame's batched UI vertices
	float *cpu_verts;
	uint32_t vert_count;

	// Smoothly interpolated accent color & audio energy
	float cur_accent[3];
	float smooth_bass;
	float smooth_mid;
	float smooth_mic; // Karaoke accompaniment: smoothed mic envelope (v1.6.4)
};

// v1.6.6 language: 0=PT (default), 1=EN. Brand, paths and cache values stay PT.
static int g_ui_lang = 0;
void ui_set_language(int lang) { g_ui_lang = (lang == 1) ? 1 : 0; }
int ui_get_language(void) { return g_ui_lang; }
const char *ui_t(const char *pt, const char *en) { return g_ui_lang == 1 ? en : pt; }
const char *ui_eq_name(int preset)
{
	static const char *pt[12] = {"Normal","Grave Forte","Sub-Grave","Pop","Rock","Funk / Trap","Sertanejo","Eletrônica","Hip-Hop","Vocal","Acústico","Noturno"};
	static const char *en[12] = {"Normal","Heavy Bass","Sub-Bass","Pop","Rock","Funk / Trap","Sertanejo","Electronic","Hip-Hop","Vocal","Acoustic","Night"};
	if (preset < 0 || preset > 11) preset = 0;
	return g_ui_lang == 1 ? en[preset] : pt[preset];
}
const char *ui_view_label(int view_mode)
{
	if (g_ui_lang != 1) return browser_view_mode_label((BrowserViewMode)view_mode);
	switch (view_mode) {
	case VIEW_ALL_SONGS: return "SONGS";
	case VIEW_ARTISTS: return "ARTISTS";
	case VIEW_GENRES: return "GENRES";
	case VIEW_PLAYLISTS: return "PLAYLISTS";
	case VIEW_FOLDERS:
	default: return "FOLDERS";
	}
}
const char *ui_drive_display(const char *label)
{
	if (!label || g_ui_lang != 1) return label ? label : "";
	if (strcmp(label, "HD Interno") == 0) return "Internal HDD";
	if (strcmp(label, "Memória 1") == 0) return "Memory 1";
	if (strcmp(label, "Memória 2") == 0) return "Memory 2";
	if (strcmp(label, "Pasta App") == 0) return "App Folder";
	return label;
}
const char *ui_layout_mode_label(UiLayoutMode mode)
{
	if (g_ui_lang == 1) {
		switch (mode) {
		case UI_LAYOUT_WALLPAPER: return "Wallpaper Cover";
		case UI_LAYOUT_HIGHLIGHT: return "Cover Highlight";
		case UI_LAYOUT_KARAOKE:   return "Karaoke";
		case UI_LAYOUT_COMPACT:   return "Compact";
		case UI_LAYOUT_GIANT:     return "Giant Cover";
		case UI_LAYOUT_CLASSIC:
		default:                  return "Classic";
		}
	}
	switch (mode) {
	case UI_LAYOUT_WALLPAPER: return "Capa de Fundo";
	case UI_LAYOUT_HIGHLIGHT: return "Capa Destaque";
	case UI_LAYOUT_KARAOKE:   return "Karaokê";
	case UI_LAYOUT_COMPACT:   return "Compacto";
	case UI_LAYOUT_GIANT:     return "Capa Gigante";
	case UI_LAYOUT_CLASSIC:
	default:                  return "Clássico";
	}
}

static inline void gpu_put_f32(volatile uint32_t *dst, float val)
{
	uint32_t bits;
	memcpy(&bits, &val, sizeof(bits));
	*dst = bits;
}

static inline float wrap_angle_pi(float a)
{
	const float two_pi = 2.0f * (float)M_PI;
	a = fmodf(a, two_pi);
	if (a > (float)M_PI)
		a -= two_pi;
	if (a < -(float)M_PI)
		a += two_pi;
	return a;
}

static inline uint32_t rgba_to_argb(float r, float g, float b, float a)
{
	int ri = (int)(r * 255.0f + 0.5f);
	int gi = (int)(g * 255.0f + 0.5f);
	int bi = (int)(b * 255.0f + 0.5f);
	int ai = (int)(a * 255.0f + 0.5f);
	if (ri < 0) ri = 0; else if (ri > 255) ri = 255;
	if (gi < 0) gi = 0; else if (gi > 255) gi = 255;
	if (bi < 0) bi = 0; else if (bi > 255) bi = 255;
	if (ai < 0) ai = 0; else if (ai > 255) ai = 255;
	return ((uint32_t)ai << 24) | ((uint32_t)ri << 16) | ((uint32_t)gi << 8) | (uint32_t)bi;
}

static void write_pos_uv_quad(volatile uint32_t *dst, float x0, float y0, float x1, float y1)
{
	const float v[16] = {
		x0, y0, 0.0f, 0.0f,
		x1, y0, 1.0f, 0.0f,
		x0, y1, 0.0f, 1.0f,
		x1, y1, 1.0f, 1.0f,
	};
	for (int i = 0; i < 16; i++)
		gpu_put_f32(dst + i, v[i]);
}

// Push one anti-aliased rounded rectangle (solid or border, optional vertical gradient)
static void ui_push_rrect_grad(UiGpu *ui, float x, float y, float w, float h, float radius, float border,
	const float top_rgba[4], const float bot_rgba[4])
{
	if (w <= 0.5f || h <= 0.5f)
		return;
	if (ui->vert_count + 6 > UI_SLOT_VERTS)
		return;

	float hw = w * 0.5f;
	float hh = h * 0.5f;
	if (radius > hw) radius = hw;
	if (radius > hh) radius = hh;
	if (radius < 0.0f) radius = 0.0f;

	float pad = 1.0f;
	float x0 = x - pad, y0 = y - pad;
	float x1 = x + w + pad, y1 = y + h + pad;
	float lx0 = -hw - pad, ly0 = -hh - pad;
	float lx1 =  hw + pad, ly1 =  hh + pad;

	float *out = ui->cpu_verts + (size_t)ui->vert_count * UI_FLOATS_PER_VERT;

	const float corners[6][8] = {
		{ x0, y0, top_rgba[0], top_rgba[1], top_rgba[2], top_rgba[3], lx0, ly0 },
		{ x1, y0, top_rgba[0], top_rgba[1], top_rgba[2], top_rgba[3], lx1, ly0 },
		{ x0, y1, bot_rgba[0], bot_rgba[1], bot_rgba[2], bot_rgba[3], lx0, ly1 },
		{ x1, y0, top_rgba[0], top_rgba[1], top_rgba[2], top_rgba[3], lx1, ly0 },
		{ x1, y1, bot_rgba[0], bot_rgba[1], bot_rgba[2], bot_rgba[3], lx1, ly1 },
		{ x0, y1, bot_rgba[0], bot_rgba[1], bot_rgba[2], bot_rgba[3], lx0, ly1 },
	};

	for (int i = 0; i < 6; i++) {
		float *v = out + i * UI_FLOATS_PER_VERT;
		v[0] = corners[i][0];
		v[1] = corners[i][1];
		v[2] = corners[i][2];
		v[3] = corners[i][3];
		v[4] = corners[i][4];
		v[5] = corners[i][5];
		v[6] = corners[i][6];
		v[7] = corners[i][7];
		v[8] = hw;
		v[9] = hh;
		v[10] = radius;
		v[11] = border;
	}
	ui->vert_count += 6;
}

static void ui_push_rrect(UiGpu *ui, float x, float y, float w, float h, float radius, float r, float g, float b, float a)
{
	const float c[4] = { r, g, b, a };
	ui_push_rrect_grad(ui, x, y, w, h, radius, 0.0f, c, c);
}

static void ui_push_border(UiGpu *ui, float x, float y, float w, float h, float radius, float thickness, float r, float g, float b, float a)
{
	const float c[4] = { r, g, b, a };
	ui_push_rrect_grad(ui, x, y, w, h, radius, thickness, c, c);
}

static void format_time_mmss(double sec, char *out, size_t cap)
{
	if (sec < 0.0 || !isfinite(sec))
		sec = 0.0;
	int total = (int)(sec + 0.5);
	int mins = total / 60;
	int secs = total % 60;
	if (mins >= 60) {
		int hrs = mins / 60;
		mins %= 60;
		snprintf(out, cap, "%d:%02d:%02d", hrs, mins, secs);
	} else {
		snprintf(out, cap, "%02d:%02d", mins, secs);
	}
}

UiGpu *ui_gpu_open(uint32_t *out_width, uint32_t *out_height)
{
	if (!NT_SUCCESS(xsdk_gpu_open()))
		return NULL;

	uint32_t w = 1280, h = 720;
	if (!NT_SUCCESS(xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &w, &h))) {
		xsdk_gpu_close();
		return NULL;
	}

	UiGpu *ui = (UiGpu *)calloc(1, sizeof(UiGpu));
	if (!ui) {
		xsdk_present_close();
		xsdk_gpu_close();
		return NULL;
	}

	ui->width = w;
	ui->height = h;
	ui->cur_accent[0] = 0.12f;
	ui->cur_accent[1] = 0.84f;
	ui->cur_accent[2] = 0.38f;

	ui->font = ui_font_open();
	if (!ui->font) {
		ui_gpu_close(ui);
		return NULL;
	}

	ui->cpu_verts = (float *)malloc((size_t)UI_SLOT_BYTES);
	if (!ui->cpu_verts) {
		ui_gpu_close(ui);
		return NULL;
	}

	bool ok = true;
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->bg_vs, bg_vert.container, bg_vert.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->bg_ps, bg_frag.container, bg_frag.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->ui_vs, ui_vert.container, ui_vert.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->ui_ps, ui_frag.container, ui_frag.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->art_vs, art_vert.container, art_vert.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&ui->art_ps, art_frag.container, art_frag.container_bytes));

	const XsdkVertexElement pos_uv_layout[] = {
		{ .usage = XSDK_USAGE_POSITION, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 0 },
		{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 8 },
	};
	const uint32_t pos_uv_stride = 16;

	const XsdkVertexElement ui_layout[] = {
		{ .usage = XSDK_USAGE_POSITION, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 0 },
		{ .usage = XSDK_USAGE_COLOR,    .usage_index = 0, .format = XSDK_VERTEX_FLOAT4, .stream = 0, .offset_bytes = 8 },
		{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 24 },
		{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 1, .format = XSDK_VERTEX_FLOAT4, .stream = 0, .offset_bytes = 32 },
	};
	const uint32_t ui_stride = UI_STRIDE_BYTES;

	ok = ok && NT_SUCCESS(xsdk_shader_set_vertex_layout(&ui->bg_vs, pos_uv_layout, 2, &pos_uv_stride));
	ok = ok && NT_SUCCESS(xsdk_shader_set_vertex_layout(&ui->art_vs, pos_uv_layout, 2, &pos_uv_stride));
	ok = ok && NT_SUCCESS(xsdk_shader_set_vertex_layout(&ui->ui_vs, ui_layout, 4, &ui_stride));

	const uint32_t static_region = 256;
	const uint32_t total_gpu_bytes = static_region + UI_RING_SLOTS * UI_SLOT_BYTES;
	ui->gpu_mem = xsdk_gpu_alloc(total_gpu_bytes);
	if (!ok || !ui->gpu_mem) {
		ui_gpu_close(ui);
		return NULL;
	}
	ui->gpu_mem_addr = xsdk_gpu_address(ui->gpu_mem);

	volatile uint32_t *bg_q = ui->gpu_mem;
	const float bg_verts[16] = {
		-1.0f,  1.0f, 0.0f, 0.0f,
		 1.0f,  1.0f, 1.0f, 0.0f,
		-1.0f, -1.0f, 0.0f, 1.0f,
		 1.0f, -1.0f, 1.0f, 1.0f,
	};
	for (int i = 0; i < 16; i++)
		gpu_put_f32(bg_q + i, bg_verts[i]);
	ui->bg_quad_addr = ui->gpu_mem_addr;

	volatile uint32_t *art_q = ui->gpu_mem + 16;
	write_pos_uv_quad(art_q, 853.0f, 108.0f, 853.0f + 276.0f, 108.0f + 276.0f);
	ui->art_quad_addr = ui->gpu_mem_addr + 64;

	volatile uint32_t *art_big_q = ui->gpu_mem + 32;
	write_pos_uv_quad(art_big_q, 839.0f, 104.0f, 839.0f + 304.0f, 104.0f + 304.0f);
	ui->art_quad_big_addr = ui->gpu_mem_addr + 128;

	// v1.6.4 extra layouts: small cover (Karaoke/Compacto) and giant cover.
	volatile uint32_t *art_small_q = ui->gpu_mem + 48;
	write_pos_uv_quad(art_small_q, 893.0f, 112.0f, 893.0f + 196.0f, 112.0f + 196.0f);
	ui->art_quad_small_addr = ui->gpu_mem_addr + 192;

	volatile uint32_t *art_giant_q = ui->gpu_mem + 64;
	write_pos_uv_quad(art_giant_q, 811.0f, 104.0f, 811.0f + 360.0f, 104.0f + 360.0f);
	ui->art_quad_giant_addr = ui->gpu_mem_addr + 256;

	__asm__ volatile("sync" ::: "memory");
	xsdk_gpu_invalidate(ui->gpu_mem_addr, 320);

	for (uint32_t s = 0; s < UI_RING_SLOTS; s++) {
		uint32_t off = static_region + s * UI_SLOT_BYTES;
		ui->slot_ptr[s] = ui->gpu_mem + off / 4;
		ui->slot_addr[s] = ui->gpu_mem_addr + off;
	}

	if (NT_SUCCESS(xsdk_texture_create(&ui->art_tex, XSDK_FORMAT_A8R8G8B8, META_ART_SIZE, META_ART_SIZE, 1, true))) {
		uint32_t *blank = (uint32_t *)calloc((size_t)META_ART_SIZE * META_ART_SIZE, sizeof(uint32_t));
		if (blank) {
			xsdk_texture_upload(&ui->art_tex, 0, blank, META_ART_SIZE * 4);
			xsdk_gpu_invalidate(ui->art_tex.address, ui->art_tex.size_bytes);
			free(blank);
		}
		const XsdkSampler samp = {
			.mag_filter = XSDK_FILTER_LINEAR,
			.min_filter = XSDK_FILTER_LINEAR,
			.mip_filter = XSDK_FILTER_POINT,
			.address_u = XSDK_ADDRESS_CLAMP,
			.address_v = XSDK_ADDRESS_CLAMP,
			.address_w = XSDK_ADDRESS_CLAMP,
		};
		xsdk_texture_sampler_state(&ui->art_sampler, &samp);
		ui->art_ready = true;
	}

	const XsdkBlend alpha_b = {
		.color_source = XSDK_BLEND_SRC_ALPHA,
		.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE,
		.alpha_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = XSDK_WRITE_ALL,
	};
	const XsdkBlend opaque_b = {
		.color_source = XSDK_BLEND_ONE,
		.color_dest = XSDK_BLEND_ZERO,
		.color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE,
		.alpha_dest = XSDK_BLEND_ZERO,
		.alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = XSDK_WRITE_ALL,
	};
	xsdk_gpu_blend_state(&ui->blend_alpha, &alpha_b);
	xsdk_gpu_blend_state(&ui->blend_opaque, &opaque_b);
	xsdk_gpu_depth_stencil_state(&ui->depth_off, &(const XsdkDepthStencil){ .depth_test = false });
	xsdk_gpu_raster_state(&ui->raster_none, &(const XsdkRaster){ .cull = XSDK_CULL_NONE });

	if (out_width) *out_width = w;
	if (out_height) *out_height = h;
	return ui;
}

void ui_gpu_close(UiGpu *ui)
{
	if (!ui)
		return;
	xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
	if (ui->font)
		ui_font_close(ui->font);
	if (ui->art_ready)
		xsdk_texture_free(&ui->art_tex);
	if (ui->gpu_mem)
		xsdk_gpu_free(ui->gpu_mem);
	xsdk_shader_free(&ui->art_ps);
	xsdk_shader_free(&ui->art_vs);
	xsdk_shader_free(&ui->ui_ps);
	xsdk_shader_free(&ui->ui_vs);
	xsdk_shader_free(&ui->bg_ps);
	xsdk_shader_free(&ui->bg_vs);
	free(ui->cpu_verts);
	free(ui);

	xsdk_present_close();
	xsdk_gpu_close();
}

void ui_gpu_upload_art(UiGpu *ui, const uint32_t *argb_256x256)
{
	if (!ui || !ui->art_ready || !argb_256x256)
		return;
	xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
	xsdk_texture_upload(&ui->art_tex, 0, argb_256x256, META_ART_SIZE * 4);
	xsdk_gpu_invalidate(ui->art_tex.address, ui->art_tex.size_bytes);
}

static void get_entry_badge_color(const BrowserEntry *e, float out[3])
{
	switch (e->kind) {
	case ENTRY_DIR:
		out[0] = 0.96f; out[1] = 0.62f; out[2] = 0.04f; // Warm amber
		return;
	case ENTRY_ARTIST:
		out[0] = 0.32f; out[1] = 0.66f; out[2] = 0.98f; // Azure blue
		return;
	case ENTRY_GENRE:
		out[0] = 0.80f; out[1] = 0.44f; out[2] = 0.98f; // Vivid violet
		return;
	case ENTRY_PLAYLIST:
		out[0] = 0.16f; out[1] = 0.84f; out[2] = 0.52f; // Emerald green
		return;
	case ENTRY_NEW_PLAYLIST:
		out[0] = 0.98f; out[1] = 0.75f; out[2] = 0.14f; // Bright gold
		return;
	default:
		break;
	}
	switch (e->format) {
	case AUDIO_FMT_MP3:  out[0] = 0.22f; out[1] = 0.74f; out[2] = 0.97f; break;
	case AUDIO_FMT_FLAC: out[0] = 0.68f; out[1] = 0.42f; out[2] = 0.98f; break;
	case AUDIO_FMT_WAV:  out[0] = 0.20f; out[1] = 0.83f; out[2] = 0.60f; break;
	case AUDIO_FMT_OGG:  out[0] = 0.96f; out[1] = 0.45f; out[2] = 0.71f; break;
	default:             out[0] = 0.58f; out[1] = 0.64f; out[2] = 0.72f; break;
	}
}

static const char *get_y_button_label(const Browser *browser)
{
	if (browser->drive_count == 0)
		return ui_t("Buscar","Search");
	const BrowserEntry *sel = browser_selected(browser);
	if (browser->view_mode == VIEW_PLAYLISTS) {
		if (browser->in_group)
			return ui_t("Remover","Remove");
		if (sel && sel->kind == ENTRY_PLAYLIST)
			return ui_t("Excluir","Delete");
		return ui_t("Nova PL","New PL");
	}
	if (sel && sel->kind == ENTRY_DIR)
		return ui_t("+Pasta","+Folder");
	return ui_t("+Playlist","+Playlist");
}

bool ui_gpu_render_frame(UiGpu *ui, const Browser *browser, const AudioSnapshot *audio, const UiAppState *app)
{
	if (!ui || !browser || !audio || !app)
		return false;

	uint32_t fb_addr = 0;
	if (!NT_SUCCESS(xsdk_present_begin(&fb_addr, 2000)))
		return false;

	ui->cur_accent[0] += (audio->accent_r - ui->cur_accent[0]) * 0.08f;
	ui->cur_accent[1] += (audio->accent_g - ui->cur_accent[1]) * 0.08f;
	ui->cur_accent[2] += (audio->accent_b - ui->cur_accent[2]) * 0.08f;
	ui->smooth_bass += (audio->bass_energy - ui->smooth_bass) * 0.22f;
	ui->smooth_mid += (audio->mid_energy - ui->smooth_mid) * 0.18f;
	// Karaoke accompaniment pulse (v1.6.4): mic envelope with fast-ish attack and
	// slower release so the beat pulse follows the voice without nervous flicker.
	// Works with the music paused (mic live only). Ignored when accompaniment is off.
	{
		float mic_tgt = (audio->karaoke_accomp && audio->mic_active) ? audio->mic_level : 0.0f;
		if (mic_tgt < 0.0f) mic_tgt = 0.0f;
		if (mic_tgt > 1.0f) mic_tgt = 1.0f;
		if (mic_tgt > ui->smooth_mic)
			ui->smooth_mic += (mic_tgt - ui->smooth_mic) * 0.35f;
		else
			ui->smooth_mic += (mic_tgt - ui->smooth_mic) * 0.10f;
	}
	// Combined beat energy for the Karaoke stage: music bass + mic pulse.
	const float karaoke_pulse = (app->modal_mode == UI_MODAL_KARAOKE && audio->karaoke_accomp)
		? ui->smooth_bass * 0.55f + ui->smooth_mic * 0.85f : 0.0f;

	const float ar = ui->cur_accent[0];
	const float ag = ui->cur_accent[1];
	const float ab = ui->cur_accent[2];
	const uint32_t accent_argb = rgba_to_argb(ar, ag, ab, 1.0f);

	uint32_t slot = ui->frame_idx & 1u;
	if (ui->slot_has_fence[slot]) {
		xsdk_gpu_wait(ui->slot_fence[slot], 1000);
	}

	ui->vert_count = 0;

	const bool bg_wall = (app->layout_mode != UI_LAYOUT_CLASSIC && app->layout_mode != UI_LAYOUT_COMPACT && audio->has_art);
	const bool big_art = (app->layout_mode == UI_LAYOUT_HIGHLIGHT);
	const bool giant_art = (app->layout_mode == UI_LAYOUT_GIANT);
	const bool small_art = (app->layout_mode == UI_LAYOUT_KARAOKE || app->layout_mode == UI_LAYOUT_COMPACT);
	const float hdr_alpha  = bg_wall ? ((big_art || giant_art) ? 0.70f : 0.74f) : 0.88f;
	const float left_alpha = bg_wall ? ((big_art || giant_art) ? 0.60f : 0.66f) : 0.82f;
	const float right_alpha = bg_wall ? ((big_art || giant_art) ? 0.50f : 0.58f) : 0.82f;
	const float bot_alpha  = bg_wall ? ((big_art || giant_art) ? 0.72f : 0.76f) : 0.88f;

	// ------------------------------------------------------------------
	// 1) Top Header Bar (x=44..1236, y=30..84, h=54)
	// ------------------------------------------------------------------
	{
		const float top_h[4] = { 0.056f, 0.084f, 0.150f, hdr_alpha };
		const float bot_h[4] = { 0.038f, 0.058f, 0.110f, hdr_alpha };
		ui_push_rrect_grad(ui, 44, 30, 1192, 54, 15, 0.0f, top_h, bot_h);
		ui_push_border(ui, 44, 30, 1192, 54, 15, 1.2f, 1.0f, 1.0f, 1.0f, 0.11f);
	}
	// Brand glowing dot + version pill
	ui_push_rrect(ui, 62, 48, 18, 18, 9, ar, ag, ab, 0.96f);
	ui_push_rrect(ui, 286, 46, 44, 22, 11, ar, ag, ab, 0.20f);
	ui_push_border(ui, 286, 46, 44, 22, 11, 1.0f, ar, ag, ab, 0.55f);

	// Drive pills (up to 4 compact pills: x=344..720)
	float pill_x = 344.0f;
	for (int d = 0; d < browser->drive_count && d < 4; d++) {
		bool active = (d == browser->active_drive);
		float pw = 86.0f;
		if (active) {
			ui_push_rrect(ui, pill_x, 41, pw, 32, 11, ar, ag, ab, 0.26f);
			ui_push_border(ui, pill_x, 41, pw, 32, 11, 1.4f, ar, ag, ab, 0.92f);
		} else {
			ui_push_rrect(ui, pill_x, 41, pw, 32, 11, 1.0f, 1.0f, 1.0f, 0.05f);
			ui_push_border(ui, pill_x, 41, pw, 32, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.09f);
		}
		pill_x += pw + 8.0f;
	}

	// Live Wi-Fi / DLNA / FTP Status Pill (x=724..932, w=208)
	if ((app->web_cast.running && app->web_cast.has_ip) || (app->ftp.running && app->ftp.has_ip)) {
		ui_push_rrect(ui, 724, 41, 208, 32, 11, 0.08f, 0.72f, 0.42f, 0.22f);
		ui_push_border(ui, 724, 41, 208, 32, 11, 1.3f, 0.16f, 0.88f, 0.52f, 0.88f);
		ui_push_rrect(ui, 736, 52, 10, 10, 5, 0.18f, 0.92f, 0.54f, 1.0f);
	} else if (app->web_cast.running || app->ftp.running) {
		ui_push_rrect(ui, 724, 41, 208, 32, 11, 0.95f, 0.65f, 0.10f, 0.18f);
		ui_push_border(ui, 724, 41, 208, 32, 11, 1.2f, 0.96f, 0.70f, 0.15f, 0.75f);
		ui_push_rrect(ui, 736, 52, 10, 10, 5, 0.98f, 0.75f, 0.18f, 1.0f);
	} else {
		ui_push_rrect(ui, 724, 41, 208, 32, 11, 1.0f, 1.0f, 1.0f, 0.05f);
		ui_push_border(ui, 724, 41, 208, 32, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);
		ui_push_rrect(ui, 736, 52, 10, 10, 5, 0.45f, 0.52f, 0.64f, 0.85f);
	}

	// EQ Pill (x=940..1106, w=166)
	if (audio->eq_preset > 0) {
		ui_push_rrect(ui, 940, 41, 166, 32, 11, ar, ag, ab, 0.22f);
		ui_push_border(ui, 940, 41, 166, 32, 11, 1.2f, ar, ag, ab, 0.82f);
	} else {
		ui_push_rrect(ui, 940, 41, 166, 32, 11, 1.0f, 1.0f, 1.0f, 0.06f);
		ui_push_border(ui, 940, 41, 166, 32, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);
	}

	// Volume Pill (x=1114..1222, w=108)
	ui_push_rrect(ui, 1114, 41, 108, 32, 11, 1.0f, 1.0f, 1.0f, 0.06f);
	ui_push_border(ui, 1114, 41, 108, 32, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);

	// ------------------------------------------------------------------
	// 2) Left Panel: 5-Tab Library Browser (x=44..728, y=98..620)
	// ------------------------------------------------------------------
	ui_push_rrect(ui, 44, 98, 684, 522, 17, 0.042f, 0.064f, 0.118f, left_alpha);
	ui_push_border(ui, 44, 98, 684, 522, 17, 1.2f, 1.0f, 1.0f, 1.0f, bg_wall ? 0.16f : 0.10f);

	// 5 Navigation Tabs (PASTAS | MÚSICAS | ARTISTAS | RITMOS | PLAYLISTS)
	const float tab_y = 107.0f;
	const float tab_h = 30.0f;
	const float tab_w = 127.0f;
	const float tab_gap = 6.25f;
	for (int t = 0; t < VIEW_MODE_COUNT; t++) {
		float tx = 56.0f + (float)t * (tab_w + tab_gap);
		bool active = ((int)browser->view_mode == t);
		if (active) {
			float tc[4] = { ar, ag, ab, 0.34f };
			float bc[4] = { ar, ag, ab, 0.18f };
			ui_push_rrect_grad(ui, tx, tab_y, tab_w, tab_h, 10, 0.0f, tc, bc);
			ui_push_border(ui, tx, tab_y, tab_w, tab_h, 10, 1.3f, ar, ag, ab, 0.92f);
		} else {
			ui_push_rrect(ui, tx, tab_y, tab_w, tab_h, 10, 0.025f, 0.040f, 0.078f, 0.72f);
			ui_push_border(ui, tx, tab_y, tab_w, tab_h, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.07f);
		}
	}

	// Sub-header breadcrumb bar (y=142..166)
	ui_push_rrect(ui, 56, 142, 660, 24, 8, 0.024f, 0.038f, 0.074f, 0.84f);

	// Indexing / Scanning progress bar
	int idx_done = 0, idx_total = 0;
	bool indexing = browser_is_indexing(browser, &idx_done, &idx_total);
	if (indexing) {
		if (idx_total > 0) {
			float frac = (float)idx_done / (float)idx_total;
			if (frac < 0.03f) frac = 0.03f;
			if (frac > 1.0f) frac = 1.0f;
			ui_push_rrect(ui, 58, 163, 656.0f * frac, 3, 1.5f, ar, ag, ab, 0.95f);
		} else {
			float scan_w = 180.0f;
			float scan_t = 0.5f + 0.5f * sinf(wrap_angle_pi(app->time_sec * 3.5f));
			float scan_x = 58.0f + scan_t * (656.0f - scan_w);
			ui_push_rrect(ui, scan_x, 163, scan_w, 3, 1.5f, ar, ag, ab, 0.95f);
		}
	}

	// Browser rows (10 rows, 44 px high, y=172..612)
	int item_count = 0;
	const BrowserEntry *items = browser_items(browser, &item_count);
	const float list_y0 = 172.0f;
	const float row_h = 44.0f;

	for (int r = 0; r < UI_VISIBLE_ROWS; r++) {
		int idx = browser->scroll_top + r;
		if (idx >= item_count)
			break;
		const BrowserEntry *e = &items[idx];
		float ry = list_y0 + (float)r * row_h;
		bool selected = (idx == browser->cursor);
		bool playing_here = (e->kind == ENTRY_TRACK && audio->current_path[0] && strcmp(e->path, audio->current_path) == 0);

		if (selected) {
			float top_c[4] = { ar * 0.26f + 0.08f, ag * 0.26f + 0.11f, ab * 0.26f + 0.18f, 0.94f };
			float bot_c[4] = { ar * 0.16f + 0.05f, ag * 0.16f + 0.08f, ab * 0.16f + 0.14f, 0.94f };
			ui_push_rrect_grad(ui, 56, ry, 646, row_h - 4.0f, 11, 0.0f, top_c, bot_c);
			ui_push_border(ui, 56, ry, 646, row_h - 4.0f, 11, 1.3f, ar, ag, ab, 0.88f);
			ui_push_rrect(ui, 58, ry + 7.0f, 4.0f, row_h - 18.0f, 2.0f, ar, ag, ab, 1.0f);
		} else if (playing_here) {
			ui_push_rrect(ui, 56, ry, 646, row_h - 4.0f, 11, ar * 0.16f + 0.05f, ag * 0.16f + 0.07f, ab * 0.16f + 0.12f, 0.74f);
		} else if ((r & 1) == 1) {
			ui_push_rrect(ui, 56, ry, 646, row_h - 4.0f, 11, 1.0f, 1.0f, 1.0f, 0.025f);
		}

		float bc[3];
		get_entry_badge_color(e, bc);
		ui_push_rrect(ui, 634, ry + 8.0f, 58, 24, 8, bc[0], bc[1], bc[2], selected ? 0.30f : 0.17f);
		ui_push_border(ui, 634, ry + 8.0f, 58, 24, 8, 1.0f, bc[0], bc[1], bc[2], selected ? 0.88f : 0.45f);
	}

	if (item_count > UI_VISIBLE_ROWS) {
		float track_y = list_y0;
		float track_h = UI_VISIBLE_ROWS * row_h - 6.0f;
		ui_push_rrect(ui, 710, track_y, 6, track_h, 3, 1.0f, 1.0f, 1.0f, 0.08f);
		float thumb_h = track_h * ((float)UI_VISIBLE_ROWS / (float)item_count);
		if (thumb_h < 28.0f) thumb_h = 28.0f;
		float max_scroll = (float)(item_count - UI_VISIBLE_ROWS);
		float scroll_frac = max_scroll > 0.0f ? ((float)browser->scroll_top / max_scroll) : 0.0f;
		float thumb_y = track_y + scroll_frac * (track_h - thumb_h);
		ui_push_rrect(ui, 710, thumb_y, 6, thumb_h, 3, ar, ag, ab, 0.85f);
	}

	// ------------------------------------------------------------------
	// 3) Right Panel: Now Playing + Live 24-Band Visualizer (x=746..1236, y=98..620)
	// ------------------------------------------------------------------
	ui_push_rrect(ui, 746, 98, 490, 522, 17, 0.042f, 0.064f, 0.118f, right_alpha);
	ui_push_border(ui, 746, 98, 490, 522, 17, 1.2f, 1.0f, 1.0f, 1.0f, bg_wall ? 0.18f : 0.10f);

	// Album cover drop shadow + glowing bass-reactive frame
	if (giant_art) {
		ui_push_rrect(ui, 807, 108, 368, 364, 20, 0.0f, 0.0f, 0.0f, 0.54f);
		ui_push_border(ui, 809, 102, 364, 364, 19, 2.2f, ar, ag, ab, 0.44f + 0.48f * ui->smooth_bass);
	} else if (big_art) {
		ui_push_rrect(ui, 835, 108, 312, 308, 19, 0.0f, 0.0f, 0.0f, 0.54f);
		ui_push_border(ui, 837, 102, 308, 308, 18, 2.0f, ar, ag, ab, 0.44f + 0.48f * ui->smooth_bass);
	} else if (small_art) {
		ui_push_rrect(ui, 889, 116, 204, 200, 16, 0.0f, 0.0f, 0.0f, 0.50f);
		ui_push_border(ui, 891, 110, 200, 200, 15, 1.7f, ar, ag, ab, 0.38f + 0.48f * ui->smooth_bass);
	} else {
		ui_push_rrect(ui, 849, 112, 284, 280, 18, 0.0f, 0.0f, 0.0f, 0.50f);
		ui_push_border(ui, 851, 106, 280, 280, 17, 1.8f, ar, ag, ab, 0.38f + 0.48f * ui->smooth_bass);
	}

	const float tech_y = giant_art ? 513.0f : big_art ? 457.0f : small_art ? 355.0f : 439.0f;
	const float tech_h = big_art ? 20.0f  : 22.0f;
	ui_push_rrect(ui, 774, tech_y, 434, tech_h, 10, 0.022f, 0.038f, 0.076f, bg_wall ? 0.72f : 0.82f);
	ui_push_border(ui, 774, tech_y, 434, tech_h, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);

	const float spec_y = giant_art ? 538.0f : big_art ? 482.0f : small_art ? 382.0f : 468.0f;
	const float spec_h = giant_art ? 30.0f  : big_art ? 44.0f  : small_art ? 118.0f : 56.0f;
	ui_push_rrect(ui, 770, spec_y, 442, spec_h, 12, 0.018f, 0.032f, 0.064f, bg_wall ? 0.74f : 0.86f);
	ui_push_border(ui, 770, spec_y, 442, spec_h, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.09f);

	const float spec_x0 = 782.0f;
	const float spec_w = 418.0f;
	const float spec_bottom = giant_art ? 563.0f : big_art ? 521.0f : small_art ? 495.0f : 518.0f;
	const float spec_max_h  = giant_art ? 20.0f  : big_art ? 32.0f  : small_art ? 100.0f : 42.0f;
	const float band_pitch = spec_w / (float)AUDIO_SPECTRUM_BANDS;
	const float bar_w = band_pitch - 4.0f;

	for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
		float val = audio->spectrum[b];
		if (val < 0.0f) val = 0.0f;
		if (val > 1.0f) val = 1.0f;
		float bh = 4.0f + val * (spec_max_h - 4.0f);
		float bx = spec_x0 + (float)b * band_pitch + 2.0f;

		float mix_t = (float)b / (float)(AUDIO_SPECTRUM_BANDS - 1);
		float br = ar * (1.0f - 0.35f * mix_t) + 0.25f * mix_t;
		float bg_c = ag * (1.0f - 0.20f * mix_t) + 0.82f * mix_t;
		float bb = ab * (1.0f - 0.15f * mix_t) + 0.98f * mix_t;

		float top_col[4] = { br * 1.15f > 1.0f ? 1.0f : br * 1.15f,
		                     bg_c * 1.15f > 1.0f ? 1.0f : bg_c * 1.15f,
		                     bb * 1.15f > 1.0f ? 1.0f : bb * 1.15f,
		                     0.96f };
		float bot_col[4] = { br * 0.45f, bg_c * 0.45f, bb * 0.55f, 0.82f };
		ui_push_rrect_grad(ui, bx, spec_bottom - bh, bar_w, bh, 3.0f, 0.0f, top_col, bot_col);

		float pk = audio->peaks[b];
		if (pk > 0.04f) {
			float py = spec_bottom - (4.0f + pk * (spec_max_h - 4.0f)) - 4.0f;
			ui_push_rrect(ui, bx, py, bar_w, 3.0f, 1.5f, 0.95f, 0.98f, 1.0f, 0.88f);
		}
	}

	// Progress Bar
	const float prog_x = 770.0f;
	const float prog_y = giant_art ? 573.0f : 533.0f; // giant cover needs clearance below its spectrum
	const float prog_w = 442.0f;
	const float prog_h = 8.0f;
	ui_push_rrect(ui, prog_x, prog_y, prog_w, prog_h, 4.0f, 1.0f, 1.0f, 1.0f, 0.12f);

	float prog_frac = 0.0f;
	if (audio->duration_sec > 0.1) {
		prog_frac = (float)(audio->position_sec / audio->duration_sec);
		if (prog_frac < 0.0f) prog_frac = 0.0f;
		if (prog_frac > 1.0f) prog_frac = 1.0f;
	}
	if (prog_frac > 0.002f) {
		float fill_w = prog_w * prog_frac;
		if (fill_w < 8.0f) fill_w = 8.0f;
		ui_push_rrect(ui, prog_x, prog_y, fill_w, prog_h, 4.0f, ar, ag, ab, 0.96f);
		float dot_x = prog_x + prog_w * prog_frac - 7.0f;
		ui_push_rrect(ui, dot_x, prog_y - 3.0f, 14.0f, 14.0f, 7.0f, 1.0f, 1.0f, 1.0f, 0.98f);
	}

	// Transport Pills
	bool is_playing = (audio->state == AUDIO_STATE_PLAYING);
	if (is_playing) {
		ui_push_rrect(ui, 912, 566, 158, 32, 16, ar, ag, ab, 0.94f);
	} else {
		ui_push_rrect(ui, 912, 566, 158, 32, 16, 1.0f, 1.0f, 1.0f, 0.12f);
		ui_push_border(ui, 912, 566, 158, 32, 16, 1.2f, 1.0f, 1.0f, 1.0f, 0.25f);
	}

	if (app->shuffle) {
		ui_push_rrect(ui, 770, 568, 128, 28, 10, ar, ag, ab, 0.25f);
		ui_push_border(ui, 770, 568, 128, 28, 10, 1.2f, ar, ag, ab, 0.90f);
	} else {
		ui_push_rrect(ui, 770, 568, 128, 28, 10, 1.0f, 1.0f, 1.0f, 0.05f);
		ui_push_border(ui, 770, 568, 128, 28, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.09f);
	}

	if (app->repeat_mode > 0) {
		ui_push_rrect(ui, 1084, 568, 128, 28, 10, ar, ag, ab, 0.25f);
		ui_push_border(ui, 1084, 568, 128, 28, 10, 1.2f, ar, ag, ab, 0.90f);
	} else {
		ui_push_rrect(ui, 1084, 568, 128, 28, 10, 1.0f, 1.0f, 1.0f, 0.05f);
		ui_push_border(ui, 1084, 568, 128, 28, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.09f);
	}

	// ------------------------------------------------------------------
	// 4) Bottom Xbox 360 Controller Bar (x=44..1236, y=634..682)
	// ------------------------------------------------------------------
	ui_push_rrect(ui, 44, 634, 1192, 48, 14, 0.044f, 0.066f, 0.122f, bot_alpha);
	ui_push_border(ui, 44, 634, 1192, 48, 14, 1.2f, 1.0f, 1.0f, 1.0f, 0.10f);

	ui_push_rrect(ui, 58,   646, 24, 24, 12, 0.13f, 0.77f, 0.37f, 0.96f); // A
	ui_push_rrect(ui, 144,  646, 24, 24, 12, 0.93f, 0.27f, 0.27f, 0.96f); // B
	ui_push_rrect(ui, 238,  646, 24, 24, 12, 0.23f, 0.51f, 0.96f, 0.96f); // X
	ui_push_rrect(ui, 336,  646, 24, 24, 12, 0.92f, 0.70f, 0.03f, 0.96f); // Y
	ui_push_rrect(ui, 464,  646, 54, 24, 8,  1.0f,  1.0f,  1.0f,  0.14f); // D-PAD
	ui_push_rrect(ui, 580,  646, 52, 24, 8,  1.0f,  1.0f,  1.0f,  0.14f); // LT/RT
	ui_push_rrect(ui, 694,  646, 52, 24, 8,  1.0f,  1.0f,  1.0f,  0.14f); // LB/RB
	ui_push_rrect(ui, 808,  646, 30, 24, 8,  1.0f,  1.0f,  1.0f,  0.14f); // RS
	ui_push_rrect(ui, 932,  646, 54, 24, 8,  1.0f,  1.0f,  1.0f,  0.14f); // START

	// Highlighted BACK -> FTP & Capas pill
	ui_push_rrect(ui, 1034, 643, 188, 30, 10, ar, ag, ab, 0.22f);
	ui_push_border(ui, 1034, 643, 188, 30, 10, 1.2f, ar, ag, ab, 0.85f);
	ui_push_rrect(ui, 1042, 647, 46, 22, 7, ar, ag, ab, 0.95f);

	// Toast pill alpha
	float toast_alpha = 0.0f;
	if (app->toast_timer > 0.0f && app->toast_text[0]) {
		toast_alpha = app->toast_timer > 0.4f ? 1.0f : (app->toast_timer / 0.4f);
	}

	const uint32_t base_verts = ui->vert_count;

	// ------------------------------------------------------------------
	// 5) Overlay Layer: Floating Modals + Toast (drawn over Album Art!)
	// ------------------------------------------------------------------
	if (app->modal_mode != UI_MODAL_NONE) {
		ui_push_rrect(ui, 0, 0, (float)ui->width, (float)ui->height, 0, 0.01f, 0.02f, 0.05f, 0.76f);

		if (app->modal_mode == UI_MODAL_ADD_PLAYLIST) {
			const float mx = 340.0f, my = 118.0f, mw = 600.0f, mh = 484.0f;
			ui_push_rrect(ui, mx, my, mw, mh, 18, 0.048f, 0.072f, 0.135f, 0.97f);
			ui_push_border(ui, mx, my, mw, mh, 18, 1.5f, ar, ag, ab, 0.88f);

			// Scope selector pills (Esta musica / Selecionar todos / Pasta inteira)
			int sc = app->modal_pl_scope_count;
			if (sc > 3) sc = 3;
			if (sc > 1) {
				const float gap = 8.0f;
				const float total_w = mw - 44.0f;
				const float pw = (total_w - gap * (float)(sc - 1)) / (float)sc;
				for (int i = 0; i < sc; i++) {
					float px = mx + 22.0f + (float)i * (pw + gap);
					bool active = (i == app->modal_pl_scope_idx);
					if (active) {
						ui_push_rrect(ui, px, 178.0f, pw, 32.0f, 10, ar, ag, ab, 0.34f);
						ui_push_border(ui, px, 178.0f, pw, 32.0f, 10, 1.3f, ar, ag, ab, 0.94f);
					} else {
						ui_push_rrect(ui, px, 178.0f, pw, 32.0f, 10, 1.0f, 1.0f, 1.0f, 0.05f);
						ui_push_border(ui, px, 178.0f, pw, 32.0f, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.12f);
					}
				}
			}

			int m_total = browser->playlists.count + 1;
			const float m_y0 = 252.0f;
			const float m_rh = 44.0f;
			for (int r = 0; r < UI_MODAL_VISIBLE_ROWS; r++) {
				int idx = app->modal_scroll + r;
				if (idx >= m_total)
					break;
				float ry = m_y0 + (float)r * m_rh;
				bool sel = (idx == app->modal_cursor);
				if (sel) {
					ui_push_rrect(ui, mx + 20.0f, ry, mw - 40.0f, m_rh - 6.0f, 11, ar, ag, ab, 0.28f);
					ui_push_border(ui, mx + 20.0f, ry, mw - 40.0f, m_rh - 6.0f, 11, 1.3f, ar, ag, ab, 0.92f);
				} else {
					ui_push_rrect(ui, mx + 20.0f, ry, mw - 40.0f, m_rh - 6.0f, 11, 1.0f, 1.0f, 1.0f, 0.04f);
				}
			}
		} else if (app->modal_mode == UI_MODAL_CONFIRM_DELETE) {
			const float mx = 400.0f, my = 244.0f, mw = 480.0f, mh = 224.0f;
			ui_push_rrect(ui, mx, my, mw, mh, 18, 0.060f, 0.065f, 0.120f, 0.97f);
			ui_push_border(ui, mx, my, mw, mh, 18, 1.5f, 0.95f, 0.30f, 0.30f, 0.92f);

			ui_push_rrect(ui, mx + 44.0f,  my + 154.0f, 184.0f, 40.0f, 11, 0.93f, 0.27f, 0.27f, 0.88f);
				ui_push_rrect(ui, mx + 252.0f, my + 154.0f, 184.0f, 40.0f, 11, 1.0f,  1.0f,  1.0f,  0.10f);
				ui_push_border(ui, mx + 252.0f, my + 154.0f, 184.0f, 40.0f, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.25f);
			} else if (app->modal_mode == UI_MODAL_CONFIRM_DUPLICATE) {
				const float mx = 310.0f, my = 214.0f, mw = 660.0f, mh = 286.0f;
				ui_push_rrect(ui, mx, my, mw, mh, 20, 0.048f, 0.072f, 0.135f, 0.98f);
				ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, 0.96f, 0.72f, 0.12f, 0.92f);

				// [A] Só tocar 1 vez (green)
				ui_push_rrect(ui, mx + 28.0f,  my + 186.0f, 224.0f, 44.0f, 12, 0.13f, 0.77f, 0.37f, 0.90f);
				// [X] Manter repetida (blue)
				ui_push_rrect(ui, mx + 266.0f, my + 186.0f, 224.0f, 44.0f, 12, 0.22f, 0.52f, 0.96f, 0.90f);
				// [B] Cancelar (neutral)
				ui_push_rrect(ui, mx + 504.0f, my + 186.0f, 128.0f, 44.0f, 12, 1.0f, 1.0f, 1.0f, 0.10f);
				ui_push_border(ui, mx + 504.0f, my + 186.0f, 128.0f, 44.0f, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.25f);
			} else if (app->modal_mode == UI_MODAL_FTP_GUIDE) {
			const float mx = 148.0f, my = 86.0f, mw = 984.0f, mh = 548.0f;
			ui_push_rrect(ui, mx, my, mw, mh, 20, 0.044f, 0.068f, 0.128f, 0.98f);
			ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, ar, ag, ab, 0.88f);

			// Top status badge inside modal
			ui_push_rrect(ui, 478, 108, 180, 32, 16, ar, ag, ab, 0.22f);
			ui_push_border(ui, 478, 108, 180, 32, 16, 1.2f, ar, ag, ab, 0.86f);
			ui_push_rrect(ui, 668, 108, 242, 32, 16, ar, ag, ab, 0.18f);
			ui_push_border(ui, 668, 108, 242, 32, 16, 1.2f, ar, ag, ab, 0.72f);
			if (app->ftp.running && app->ftp.has_ip) {
				ui_push_rrect(ui, 922, 108, 184, 32, 16, 0.08f, 0.72f, 0.42f, 0.26f);
				ui_push_border(ui, 922, 108, 184, 32, 16, 1.3f, 0.18f, 0.92f, 0.54f, 0.95f);
			} else if (app->ftp.running) {
				ui_push_rrect(ui, 922, 108, 184, 32, 16, 0.95f, 0.65f, 0.10f, 0.24f);
				ui_push_border(ui, 922, 108, 184, 32, 16, 1.3f, 0.98f, 0.75f, 0.18f, 0.90f);
			} else {
				ui_push_rrect(ui, 922, 108, 184, 32, 16, 1.0f, 1.0f, 1.0f, 0.08f);
				ui_push_border(ui, 922, 108, 184, 32, 16, 1.0f, 1.0f, 1.0f, 1.0f, 0.20f);
			}

			// Left card: Connection details (x=174..586, y=158..542)
			ui_push_rrect(ui, 174, 158, 412, 384, 15, 0.025f, 0.042f, 0.084f, 0.92f);
			ui_push_border(ui, 174, 158, 412, 384, 15, 1.1f, 1.0f, 1.0f, 1.0f, 0.10f);

			// Highlighted IP box inside left card
			ui_push_rrect(ui, 194, 206, 372, 74, 12, ar, ag, ab, app->ftp.running ? 0.16f : 0.06f);
			ui_push_border(ui, 194, 206, 372, 74, 12, 1.3f, ar, ag, ab, app->ftp.running ? 0.78f : 0.25f);

			// Port + User/Pass mini-cards
			ui_push_rrect(ui, 194, 292, 114, 58, 11, 1.0f, 1.0f, 1.0f, 0.05f);
			ui_push_rrect(ui, 318, 292, 248, 58, 11, 1.0f, 1.0f, 1.0f, 0.05f);

			// Live transfer counter box
			ui_push_rrect(ui, 194, 362, 372, 82, 11, 1.0f, 1.0f, 1.0f, 0.04f);
			ui_push_border(ui, 194, 362, 372, 82, 11, 1.0f, 1.0f, 1.0f, 1.0f, 0.08f);

			// Folders tip box
			ui_push_rrect(ui, 194, 456, 372, 70, 11, 0.14f, 0.56f, 0.92f, 0.12f);
			ui_push_border(ui, 194, 456, 372, 70, 11, 1.0f, 0.30f, 0.68f, 0.98f, 0.35f);

			// Right card: Step-by-step Android instructions (x=602..1106, y=158..542)
				ui_push_rrect(ui, 602, 158, 504, 384, 15, 0.025f, 0.042f, 0.084f, 0.92f);
				ui_push_border(ui, 602, 158, 504, 384, 15, 1.1f, 1.0f, 1.0f, 1.0f, 0.10f);

				// 4 numbered FTP step badges (compact to fit MP3 download tutorial box below)
				for (int s = 0; s < 4; s++) {
					float sy = 198.0f + (float)s * 50.0f;
					ui_push_rrect(ui, 622, sy + 2.0f, 24, 24, 12, ar, ag, ab, 0.28f);
					ui_push_border(ui, 622, sy + 2.0f, 24, 24, 12, 1.1f, ar, ag, ab, 0.85f);
				}

				// Highlighted MP3 Download Tutorial card (x=618..1090, y=406..530)
				ui_push_rrect(ui, 618, 406, 472, 124, 12, 0.95f, 0.65f, 0.10f, 0.11f);
				ui_push_border(ui, 618, 406, 472, 124, 12, 1.2f, 0.98f, 0.76f, 0.22f, 0.58f);

				// Bottom Action Bar inside FTP Modal (y=560..608)
			// [A] Ligar/Desligar FTP (174..320)
			ui_push_rrect(ui, 174, 562, 146, 44, 12, 0.13f, 0.77f, 0.37f, 0.90f);
			// [Y] Capas Online (326..482)
			ui_push_rrect(ui, 326, 562, 156, 44, 12, 0.92f, 0.70f, 0.05f, 0.92f);
			// [LB] Capas USB (488..622)
			ui_push_rrect(ui, 488, 562, 134, 44, 12, ar, ag, ab, 0.24f);
			ui_push_border(ui, 488, 562, 134, 44, 12, 1.2f, ar, ag, ab, 0.78f);
			// [RB] Trocar Layout (628..774)
			ui_push_rrect(ui, 628, 562, 146, 44, 12, 0.58f, 0.30f, 0.94f, 0.86f);
			ui_push_border(ui, 628, 562, 146, 44, 12, 1.2f, 0.78f, 0.58f, 1.0f, 0.92f);
			// [X] Atualizar (780..896)
			ui_push_rrect(ui, 780, 562, 116, 44, 12, 0.22f, 0.52f, 0.96f, 0.88f);
			// [B] Fechar (902..998)
			ui_push_rrect(ui, 902, 562, 96, 44, 12, 1.0f, 1.0f, 1.0f, 0.10f);
			ui_push_border(ui, 902, 562, 96, 44, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.24f);
			// [START] Sair (1004..1106)
			ui_push_rrect(ui, 1004, 562, 102, 44, 12, 0.90f, 0.24f, 0.24f, 0.28f);
			ui_push_border(ui, 1004, 562, 102, 44, 12, 1.1f, 0.95f, 0.35f, 0.35f, 0.70f);
		} else if (app->modal_mode == UI_MODAL_COVER_PICKER) {
			const float mx = 220.0f, my = 104.0f, mw = 840.0f, mh = 512.0f;
			ui_push_rrect(ui, mx, my, mw, mh, 20, 0.044f, 0.068f, 0.128f, 0.98f);
			ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, ar, ag, ab, 0.88f);

			const float cy0 = 196.0f;
			const float crh = 46.0f;
			for (int r = 0; r < UI_COVER_VISIBLE_ROWS; r++) {
				int idx = app->modal_scroll + r;
				if (idx >= app->cover_count)
					break;
				float ry = cy0 + (float)r * crh;
				bool sel = (idx == app->modal_cursor);
				if (sel) {
					ui_push_rrect(ui, mx + 24.0f, ry, mw - 48.0f, crh - 6.0f, 11, ar, ag, ab, 0.28f);
					ui_push_border(ui, mx + 24.0f, ry, mw - 48.0f, crh - 6.0f, 11, 1.3f, ar, ag, ab, 0.92f);
				} else {
					ui_push_rrect(ui, mx + 24.0f, ry, mw - 48.0f, crh - 6.0f, 11, 1.0f, 1.0f, 1.0f, 0.04f);
				}
				// Source badge pill on right side of row
				ui_push_rrect(ui, mx + mw - 122.0f, ry + 8.0f, 82.0f, 24.0f, 8, ar, ag, ab, sel ? 0.35f : 0.18f);
			}

			// Bottom action pills
			ui_push_rrect(ui, 244, 544, 186, 42, 12, 0.13f, 0.77f, 0.37f, 0.90f); // A: Nesta Musica
			ui_push_rrect(ui, 440, 544, 180, 42, 12, 0.22f, 0.52f, 0.96f, 0.88f); // X: Pasta Toda
			ui_push_rrect(ui, 630, 544, 134, 42, 12, 0.92f, 0.70f, 0.05f, 0.90f); // Y: Recarregar
			ui_push_rrect(ui, 774, 544, 146, 42, 12, ar, ag, ab, 0.30f);          // RB: Online
			ui_push_border(ui, 774, 544, 146, 42, 12, 1.2f, ar, ag, ab, 0.85f);
			ui_push_rrect(ui, 930, 544, 106, 42, 12, 1.0f, 1.0f, 1.0f, 0.10f);    // B: Voltar
			ui_push_border(ui, 930, 544, 106, 42, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.25f);
		} else if (app->modal_mode == UI_MODAL_ONLINE_COVER) {
			const float mx = 180.0f, my = 88.0f, mw = 920.0f, mh = 544.0f;
			ui_push_rrect(ui, mx, my, mw, mh, 20, 0.044f, 0.068f, 0.128f, 0.98f);
			ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, ar, ag, ab, 0.88f);

			// Status + Auto-Capas toggle strip (y=170..202)
			ui_push_rrect(ui, 204, 170, 580, 32, 10, 0.024f, 0.040f, 0.080f, 0.92f);
			ui_push_border(ui, 204, 170, 580, 32, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);

			if (app->auto_online_cover) {
				ui_push_rrect(ui, 796, 170, 280, 32, 10, 0.08f, 0.72f, 0.42f, 0.24f);
				ui_push_border(ui, 796, 170, 280, 32, 10, 1.2f, 0.18f, 0.92f, 0.54f, 0.90f);
			} else {
				ui_push_rrect(ui, 796, 170, 280, 32, 10, 1.0f, 1.0f, 1.0f, 0.07f);
				ui_push_border(ui, 796, 170, 280, 32, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.22f);
			}

			// Result rows (7 rows, y=212..534)
			const float oy0 = 212.0f;
			const float orh = 46.0f;
			for (int r = 0; r < UI_COVER_VISIBLE_ROWS; r++) {
				int idx = app->modal_scroll + r;
				if (idx >= app->cover_net.result_count)
					break;
				float ry = oy0 + (float)r * orh;
				bool sel = (idx == app->modal_cursor);
				if (sel) {
					ui_push_rrect(ui, 204.0f, ry, 872.0f, orh - 6.0f, 11, ar, ag, ab, 0.28f);
					ui_push_border(ui, 204.0f, ry, 872.0f, orh - 6.0f, 11, 1.3f, ar, ag, ab, 0.92f);
				} else {
					ui_push_rrect(ui, 204.0f, ry, 872.0f, orh - 6.0f, 11, 1.0f, 1.0f, 1.0f, 0.04f);
				}
				ui_push_rrect(ui, 976.0f, ry + 8.0f, 88.0f, 24.0f, 8, ar, ag, ab, sel ? 0.36f : 0.18f);
			}

			// Bottom action bar (y=558..602)
			ui_push_rrect(ui, 204, 558, 206, 44, 12, 0.13f, 0.77f, 0.37f, 0.92f); // A: Nesta Música
			ui_push_rrect(ui, 420, 558, 194, 44, 12, 0.22f, 0.52f, 0.96f, 0.90f); // X: Pasta Toda
			ui_push_rrect(ui, 624, 558, 178, 44, 12, 0.92f, 0.70f, 0.05f, 0.92f); // Y: Digitar Busca
			ui_push_rrect(ui, 812, 558, 146, 44, 12, ar, ag, ab, 0.30f);          // RB: Capas USB
			ui_push_border(ui, 812, 558, 146, 44, 12, 1.2f, ar, ag, ab, 0.85f);
			ui_push_rrect(ui, 968, 558, 108, 44, 12, 1.0f, 1.0f, 1.0f, 0.10f);    // B: Voltar
			ui_push_border(ui, 968, 558, 108, 44, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.25f);
		} else if (app->modal_mode == UI_MODAL_PHONE_QR) {
				const float mx = 96.0f, my = 62.0f, mw = 1088.0f, mh = 596.0f;
				ui_push_rrect(ui, mx, my, mw, mh, 20, 0.042f, 0.066f, 0.126f, 0.98f);
				ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, ar, ag, ab, 0.90f);

				// Header status pill (x=612..792)
				if (app->web_cast.running && app->web_cast.has_ip) {
					ui_push_rrect(ui, 612, 81, 180, 30, 15, 0.08f, 0.72f, 0.42f, 0.26f);
					ui_push_border(ui, 612, 81, 180, 30, 15, 1.3f, 0.18f, 0.92f, 0.54f, 0.95f);
				} else if (app->web_cast.running) {
					ui_push_rrect(ui, 612, 81, 180, 30, 15, 0.95f, 0.65f, 0.10f, 0.24f);
					ui_push_border(ui, 612, 81, 180, 30, 15, 1.3f, 0.98f, 0.75f, 0.18f, 0.90f);
				} else {
					ui_push_rrect(ui, 612, 81, 180, 30, 15, 1.0f, 1.0f, 1.0f, 0.08f);
					ui_push_border(ui, 612, 81, 180, 30, 15, 1.0f, 1.0f, 1.0f, 1.0f, 0.20f);
				}
				// Header shortcut to Karaoke Mode (x=800..978)
				ui_push_rrect(ui, 800, 81, 178, 30, 15, 0.92f, 0.24f, 0.54f, 0.28f);
				ui_push_border(ui, 800, 81, 178, 30, 15, 1.3f, 0.98f, 0.44f, 0.68f, 0.92f);
				// Header shortcut to FTP & Capas (x=986..1158)
				ui_push_rrect(ui, 986, 81, 172, 30, 15, ar, ag, ab, 0.20f);
				ui_push_border(ui, 986, 81, 172, 30, 15, 1.2f, ar, ag, ab, 0.80f);

			// Left card: QR Code + live URL + counters (x=122..456, y=124..574)
			ui_push_rrect(ui, 122, 124, 334, 450, 15, 0.024f, 0.040f, 0.082f, 0.94f);
			ui_push_border(ui, 122, 124, 334, 450, 15, 1.1f, 1.0f, 1.0f, 1.0f, 0.10f);

			// QR Code crisp white quiet-zone container (260x260)
			const float qbx = 159.0f, qby = 162.0f, qbs = 260.0f;
			if (app->web_cast.running && app->web_cast.has_ip && app->qr_valid && app->qr_code.size > 0) {
				ui_push_rrect(ui, qbx, qby, qbs, qbs, 14, 1.0f, 1.0f, 1.0f, 1.0f);
				int n = app->qr_code.size;
				int mod_px = (int)(qbs / (float)(n + 8));
				if (mod_px < 4) mod_px = 4;
				float qr_px = (float)(n * mod_px);
				float ox = qbx + floorf((qbs - qr_px) * 0.5f);
				float oy = qby + floorf((qbs - qr_px) * 0.5f);
				for (int y = 0; y < n; y++) {
					int x = 0;
					while (x < n) {
						if (!qrcode_get_module(&app->qr_code, x, y)) {
							x++;
							continue;
						}
						int x0 = x;
						while (x < n && qrcode_get_module(&app->qr_code, x, y))
							x++;
						ui_push_rrect(ui,
							ox + (float)(x0 * mod_px),
							oy + (float)(y * mod_px),
							(float)((x - x0) * mod_px),
							(float)mod_px,
							0.0f, 0.02f, 0.02f, 0.02f, 1.0f);
					}
				}
			} else {
				ui_push_rrect(ui, qbx, qby, qbs, qbs, 14, 1.0f, 1.0f, 1.0f, 0.05f);
				ui_push_border(ui, qbx, qby, qbs, qbs, 14, 1.3f, ar, ag, ab, 0.45f);
			}

			// URL pill (x=138..440, y=434..472)
			ui_push_rrect(ui, 138, 434, 302, 38, 10, ar, ag, ab, app->web_cast.has_ip ? 0.18f : 0.07f);
			ui_push_border(ui, 138, 434, 302, 38, 10, 1.3f, ar, ag, ab, app->web_cast.has_ip ? 0.85f : 0.30f);

			// Live status & counters box (x=138..440, y=480..532)
			ui_push_rrect(ui, 138, 480, 302, 52, 10, 1.0f, 1.0f, 1.0f, 0.04f);
			ui_push_border(ui, 138, 480, 302, 52, 10, 1.0f, 1.0f, 1.0f, 1.0f, 0.09f);

			// Zero-Bluetooth safety strip (x=138..440, y=540..564)
			ui_push_rrect(ui, 138, 540, 302, 24, 8, 0.08f, 0.72f, 0.42f, 0.16f);
			ui_push_border(ui, 138, 540, 302, 24, 8, 1.0f, 0.18f, 0.88f, 0.54f, 0.52f);

			// Right card: Brazilian Portuguese instructions (x=470..1158, y=124..574)
			ui_push_rrect(ui, 470, 124, 688, 450, 15, 0.024f, 0.040f, 0.082f, 0.94f);
			ui_push_border(ui, 470, 124, 688, 450, 15, 1.1f, 1.0f, 1.0f, 1.0f, 0.10f);

			// Sub-card 1: Browser Panel (y=162..294)
			ui_push_rrect(ui, 486, 162, 656, 132, 12, 1.0f, 1.0f, 1.0f, 0.045f);
			ui_push_border(ui, 486, 162, 656, 132, 12, 1.1f, ar, ag, ab, 0.45f);
			ui_push_rrect(ui, 500, 172, 24, 24, 12, ar, ag, ab, 0.30f);
			ui_push_border(ui, 500, 172, 24, 24, 12, 1.1f, ar, ag, ab, 0.90f);

			// Sub-card 2: Live DLNA Audio Apps (y=304..444)
			ui_push_rrect(ui, 486, 304, 656, 140, 12, 0.14f, 0.56f, 0.92f, 0.10f);
			ui_push_border(ui, 486, 304, 656, 140, 12, 1.1f, 0.32f, 0.72f, 1.0f, 0.45f);
			ui_push_rrect(ui, 500, 314, 24, 24, 12, 0.22f, 0.62f, 0.98f, 0.32f);
			ui_push_border(ui, 500, 314, 24, 24, 12, 1.1f, 0.36f, 0.76f, 1.0f, 0.92f);

			// Sub-card 3: DRM Notice (Spotify / Netflix) (y=454..562)
			ui_push_rrect(ui, 486, 454, 656, 108, 12, 0.95f, 0.65f, 0.10f, 0.12f);
			ui_push_border(ui, 486, 454, 656, 108, 12, 1.2f, 0.98f, 0.76f, 0.22f, 0.62f);

			// Bottom action bar (y=590..634)
			ui_push_rrect(ui, 122, 590, 152, 44, 12, 0.13f, 0.77f, 0.37f, 0.90f); // A: Ligar/Parar Wi-Fi
			ui_push_rrect(ui, 282, 590, 150, 44, 12, ar, ag, ab, 0.28f);          // RT: FTP & Capas
			ui_push_border(ui, 282, 590, 150, 44, 12, 1.2f, ar, ag, ab, 0.86f);
			ui_push_rrect(ui, 440, 590, 158, 44, 12, 0.92f, 0.70f, 0.05f, 0.92f); // Y: Capas Online
			ui_push_rrect(ui, 606, 590, 136, 44, 12, 0.58f, 0.30f, 0.94f, 0.86f); // RB: Layout
			ui_push_border(ui, 606, 590, 136, 44, 12, 1.2f, 0.78f, 0.58f, 1.0f, 0.92f);
			ui_push_rrect(ui, 750, 590, 134, 44, 12, 0.22f, 0.52f, 0.96f, 0.88f); // X: Atualizar
			ui_push_rrect(ui, 892, 590, 122, 44, 12, 1.0f, 1.0f, 1.0f, 0.10f);    // B: Fechar
			ui_push_border(ui, 892, 590, 122, 44, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.24f);
			ui_push_rrect(ui, 1022, 590, 136, 44, 12, 0.90f, 0.24f, 0.24f, 0.28f); // START: Sair
				ui_push_border(ui, 1022, 590, 136, 44, 12, 1.1f, 0.95f, 0.35f, 0.35f, 0.70f);
			} else if (app->modal_mode == UI_MODAL_KARAOKE) {
				const float mx = 64.0f, my = 44.0f, mw = 1152.0f, mh = 632.0f;
				ui_push_rrect(ui, mx, my, mw, mh, 20, 0.040f, 0.056f, 0.118f, 0.98f);
				ui_push_border(ui, mx, my, mw, mh, 20, 1.6f, 0.96f, 0.34f, 0.62f, 0.90f);

				// Header Mic Status pill (x=690..926)
				if (audio->mic_active) {
					ui_push_rrect(ui, 690, 63, 236, 30, 15, 0.08f, 0.76f, 0.44f, 0.28f);
					ui_push_border(ui, 690, 63, 236, 30, 15, 1.3f, 0.22f, 0.95f, 0.58f, 0.95f);
				} else if (app->web_cast.running && app->web_cast.has_ip) {
					ui_push_rrect(ui, 690, 63, 236, 30, 15, 0.95f, 0.65f, 0.10f, 0.20f);
					ui_push_border(ui, 690, 63, 236, 30, 15, 1.2f, 0.98f, 0.76f, 0.22f, 0.85f);
				} else {
					ui_push_rrect(ui, 690, 63, 236, 30, 15, 1.0f, 1.0f, 1.0f, 0.08f);
					ui_push_border(ui, 690, 63, 236, 30, 15, 1.0f, 1.0f, 1.0f, 1.0f, 0.22f);
				}

				// Header Guide toggle pill (x=936..1190)
				if (app->karaoke_show_guide) {
					ui_push_rrect(ui, 936, 63, 254, 30, 15, 0.92f, 0.24f, 0.54f, 0.30f);
					ui_push_border(ui, 936, 63, 254, 30, 15, 1.3f, 0.98f, 0.44f, 0.68f, 0.94f);
				} else {
					ui_push_rrect(ui, 936, 63, 254, 30, 15, ar, ag, ab, 0.22f);
					ui_push_border(ui, 936, 63, 254, 30, 15, 1.2f, ar, ag, ab, 0.84f);
				}

				// Now Playing + Live Mic VU card (x=90..1190, y=108..162)
				ui_push_rrect(ui, 90, 108, 1100, 54, 13, 0.022f, 0.036f, 0.078f, 0.94f);
				ui_push_border(ui, 90, 108, 1100, 54, 13, 1.1f, 1.0f, 1.0f, 1.0f, 0.11f);

				// Mini progress bar inside Now Playing
				float k_prog = 0.0f;
				if (audio->duration_sec > 0.1) {
					k_prog = (float)(audio->position_sec / audio->duration_sec);
					if (k_prog < 0.0f) k_prog = 0.0f;
					if (k_prog > 1.0f) k_prog = 1.0f;
				}
				ui_push_rrect(ui, 106, 144, 590, 7, 3.5f, 1.0f, 1.0f, 1.0f, 0.12f);
				if (k_prog > 0.002f) {
					float pw = 590.0f * k_prog;
					if (pw < 7.0f) pw = 7.0f;
					ui_push_rrect(ui, 106, 144, pw, 7, 3.5f, 0.96f, 0.34f, 0.62f, 0.95f);
				}

				// 16-segment live microphone VU meter (x=804..1174, y=138..152)
				float m_lvl = audio->mic_active ? audio->mic_level : 0.0f;
				if (m_lvl > 1.0f) m_lvl = 1.0f;
				for (int s = 0; s < 16; s++) {
					float sx = 804.0f + (float)s * 23.2f;
					float thresh = (float)(s + 1) / 16.0f;
					bool lit = (m_lvl >= thresh - 0.04f) && audio->mic_active;
					float sr = (s >= 13) ? 0.96f : (s >= 9 ? 0.98f : 0.18f);
					float sg = (s >= 13) ? 0.28f : (s >= 9 ? 0.78f : 0.90f);
					float sb = (s >= 13) ? 0.36f : (s >= 9 ? 0.18f : 0.54f);
					ui_push_rrect(ui, sx, 139, 18.0f, 13.0f, 3.0f, sr, sg, sb, lit ? 0.95f : 0.14f);
				}

				// Center Stage (y=172..526)
				if (!app->karaoke_show_guide) {
					// Accompaniment pulse (v1.6.4): stage fill + border breathe with the
					// combined music beat + mic envelope (karaoke_pulse, already smoothed).
					float pulse_fill = 0.020f + karaoke_pulse * 0.045f;
					float pulse_bord = 0.36f + karaoke_pulse * 0.50f;
					if (pulse_bord > 0.92f) pulse_bord = 0.92f;
					ui_push_rrect(ui, 90, 172, 1100, 354, 16, pulse_fill, 0.032f, 0.072f, 0.95f);
					ui_push_border(ui, 90, 172, 1100, 354, 16, 1.2f + karaoke_pulse * 0.8f, ar, ag, ab, pulse_bord);

					if (!app->lyrics.fetching && app->lyrics.line_count > 0) {
						// Active lyric highlight strip
						float hl_a = 0.20f + karaoke_pulse * 0.22f;
						if (hl_a > 0.48f) hl_a = 0.48f;
						ui_push_rrect(ui, 122, 325, 1036, 58, 14, 0.92f, 0.24f, 0.54f, hl_a);
						ui_push_border(ui, 122, 325, 1036, 58, 14, 1.5f, 0.98f, 0.44f, 0.68f, 0.88f);
					} else if (!app->lyrics.fetching) {
						// Helpful Chrome tip callout at bottom of empty lyrics stage
						ui_push_rrect(ui, 132, 462, 1016, 44, 11, 0.95f, 0.65f, 0.10f, 0.14f);
						ui_push_border(ui, 132, 462, 1016, 44, 11, 1.1f, 0.98f, 0.76f, 0.22f, 0.58f);
					}
				} else {
					// Guide View: Left card (Chrome one-time setup)
					ui_push_rrect(ui, 90, 172, 576, 354, 15, 0.022f, 0.036f, 0.078f, 0.95f);
					ui_push_border(ui, 90, 172, 576, 354, 15, 1.2f, 0.98f, 0.44f, 0.68f, 0.55f);
					// Highlight box for chrome://flags URL
					ui_push_rrect(ui, 108, 250, 540, 34, 9, 0.92f, 0.24f, 0.54f, 0.16f);
					ui_push_border(ui, 108, 250, 540, 34, 9, 1.1f, 0.98f, 0.44f, 0.68f, 0.72f);
					// Highlight box for http://<IP>:8080
					ui_push_rrect(ui, 108, 340, 540, 34, 9, ar, ag, ab, 0.18f);
					ui_push_border(ui, 108, 340, 540, 34, 9, 1.1f, ar, ag, ab, 0.80f);

					// Right top card (Wi-Fi latency & feedback tips)
					ui_push_rrect(ui, 682, 172, 508, 170, 15, 0.95f, 0.65f, 0.10f, 0.12f);
					ui_push_border(ui, 682, 172, 508, 170, 15, 1.2f, 0.98f, 0.76f, 0.22f, 0.62f);

					// Right bottom card (Lyrics loading & saving)
					ui_push_rrect(ui, 682, 354, 508, 172, 15, 0.08f, 0.62f, 0.44f, 0.12f);
					ui_push_border(ui, 682, 354, 508, 172, 15, 1.2f, 0.18f, 0.90f, 0.56f, 0.56f);
				}

				// 4 Mixer Cards (y=536..604)
				// Card 1: Mic Volume (x=90, w=266)
				ui_push_rrect(ui, 90, 536, 266, 68, 12, 0.025f, 0.042f, 0.088f, 0.94f);
				ui_push_border(ui, 90, 536, 266, 68, 12, 1.1f, 0.22f, 0.92f, 0.58f,
					audio->mic_active ? 0.78f + ui->smooth_mic * 0.20f : 0.30f);
				ui_push_rrect(ui, 106, 583, 234, 9, 4.5f, 1.0f, 1.0f, 1.0f, 0.12f);
				{
					float f = audio->karaoke_mic_vol / 1.8f;
					if (f < 0.0f) f = 0.0f;
					if (f > 1.0f) f = 1.0f;
					if (f > 0.01f)
						ui_push_rrect(ui, 106, 583, 234.0f * f, 9, 4.5f, 0.18f, 0.90f, 0.54f, 0.95f);
				}

				// Card 2: Music Volume (x=368, w=266)
				ui_push_rrect(ui, 368, 536, 266, 68, 12, 0.025f, 0.042f, 0.088f, 0.94f);
				// Border dims while ducking is active (music lowered automatically).
				float mus_bord = 0.52f;
				if (audio->karaoke_duck && audio->karaoke_duck_gain < 0.99f)
					mus_bord = 0.52f * (0.35f + 0.65f * audio->karaoke_duck_gain);
				ui_push_border(ui, 368, 536, 266, 68, 12, 1.1f, ar, ag, ab, mus_bord);
				ui_push_rrect(ui, 384, 583, 234, 9, 4.5f, 1.0f, 1.0f, 1.0f, 0.12f);
				{
					float f = audio->karaoke_music_vol;
					if (f < 0.0f) f = 0.0f;
					if (f > 1.0f) f = 1.0f;
					if (f > 0.01f)
						ui_push_rrect(ui, 384, 583, 234.0f * f, 9, 4.5f, ar, ag, ab, 0.95f);
				}

				// Card 3: Original Vocal Reduction (x=646, w=266)
				bool vc_on = (audio->karaoke_vocal_cut > 0);
				ui_push_rrect(ui, 646, 536, 266, 68, 12,
					vc_on ? 0.18f : 0.025f, vc_on ? 0.10f : 0.042f, vc_on ? 0.30f : 0.088f, 0.94f);
				ui_push_border(ui, 646, 536, 266, 68, 12, 1.2f,
					vc_on ? 0.78f : 1.0f, vc_on ? 0.48f : 1.0f, vc_on ? 1.0f : 1.0f, vc_on ? 0.90f : 0.14f);

				// Card 4: Echo / Reverb (x=924, w=266)
				bool ec_on = (audio->karaoke_echo_level > 0);
				ui_push_rrect(ui, 924, 536, 266, 68, 12,
					ec_on ? 0.08f : 0.025f, ec_on ? 0.22f : 0.042f, ec_on ? 0.34f : 0.088f, 0.94f);
				ui_push_border(ui, 924, 536, 266, 68, 12, 1.2f,
					ec_on ? 0.32f : 1.0f, ec_on ? 0.84f : 1.0f, ec_on ? 1.0f : 1.0f, ec_on ? 0.90f : 0.14f);

				// Bottom action bar (y=614..658)
				ui_push_rrect(ui, 90, 614, 142, 44, 12, 0.13f, 0.77f, 0.37f, 0.92f);  // A: Play/Pausa
				ui_push_rrect(ui, 240, 614, 160, 44, 12, 0.92f, 0.70f, 0.05f, 0.92f); // Y: Buscar Letra
				ui_push_rrect(ui, 408, 614, 182, 44, 12, 0.22f, 0.52f, 0.96f, 0.90f); // START: Digitar Letra
				// RB pill doubles as the accompaniment status (LB+RB toggles it in main.c).
				if (audio->karaoke_accomp)
					ui_push_rrect(ui, 598, 614, 150, 44, 12, 0.58f, 0.30f, 0.94f, 0.88f);
				else
					ui_push_rrect(ui, 598, 614, 150, 44, 12, 0.25f, 0.25f, 0.28f, 0.55f);
				ui_push_rrect(ui, 756, 614, 152, 44, 12, ar, ag, ab, 0.28f);          // RT: Guia/Letras
				ui_push_border(ui, 756, 614, 152, 44, 12, 1.2f, ar, ag, ab, 0.88f);
				ui_push_rrect(ui, 916, 614, 138, 44, 12, 0.92f, 0.24f, 0.54f, 0.28f); // LT: QR Code
				ui_push_border(ui, 916, 614, 138, 44, 12, 1.2f, 0.98f, 0.44f, 0.68f, 0.90f);
				ui_push_rrect(ui, 1062, 614, 128, 44, 12, 1.0f, 1.0f, 1.0f, 0.10f);   // B: Voltar
				ui_push_border(ui, 1062, 614, 128, 44, 12, 1.0f, 1.0f, 1.0f, 1.0f, 0.26f);
			}
		}

	if (toast_alpha > 0.02f) {
		float tw = ui_font_measure(UI_FONT_SEMIBOLD, app->toast_text) + 56.0f;
		if (tw < 280.0f) tw = 280.0f;
		if (tw > 760.0f) tw = 760.0f;
		float tx0 = 640.0f - tw * 0.5f;
		ui_push_rrect(ui, tx0, 88, tw, 36, 18, 0.04f, 0.07f, 0.13f, 0.96f * toast_alpha);
		ui_push_border(ui, tx0, 88, tw, 36, 18, 1.5f, ar, ag, ab, 0.96f * toast_alpha);
	}

	const uint32_t total_verts = ui->vert_count;
	const uint32_t overlay_verts = total_verts - base_verts;

	// Upload staged UI vertices into fenced GPU ring slot
	const uint32_t ui_bytes = total_verts * UI_STRIDE_BYTES;
	const uint32_t ui_dwords = ui_bytes / 4;
	volatile uint32_t *dst_gpu = ui->slot_ptr[slot];
	const uint32_t *src_u32 = (const uint32_t *)ui->cpu_verts;
	for (uint32_t i = 0; i < ui_dwords; i++)
		dst_gpu[i] = src_u32[i];
	__asm__ volatile("sync" ::: "memory");
	if (ui_bytes > 0)
		xsdk_gpu_invalidate(ui->slot_addr[slot], ui_bytes);

	// ------------------------------------------------------------------
	// GPU Draw Passes
	// ------------------------------------------------------------------
	xsdk_gpu_set_target(ui->width, ui->height);
	xsdk_gpu_set_depth_stencil(&ui->depth_off);
	xsdk_gpu_set_raster(&ui->raster_none);

	// Pass 1: Animated Ambient Background
	xsdk_gpu_set_blend(&ui->blend_opaque);
	xsdk_gpu_set_shaders(&ui->bg_vs, &ui->bg_ps);
	xsdk_built_shader_set_literals(&bg_frag);
		const float bg_cover_amt = !bg_wall ? 0.0f : ((big_art || giant_art) ? 0.90f : 0.82f);
		const float bg_blur_rad  = !bg_wall ? 0.0f : ((big_art || giant_art) ? 0.008f : 0.018f);
		// Karaoke accompaniment (v1.6.4): ambient background pulses with music + mic
		// (karaoke_pulse is 0 outside Karaoke mode / when accompaniment is off).
		float bg_bass = ui->smooth_bass;
		if (app->modal_mode == UI_MODAL_KARAOKE && audio->karaoke_accomp) {
			bg_bass = ui->smooth_bass + karaoke_pulse * 0.45f;
			if (bg_bass > 1.4f) bg_bass = 1.4f;
		}
		const float bg_pc[8] = {
			ar, ag, ab, bg_bass,
			wrap_angle_pi(app->time_sec * 0.35f), ui->smooth_mid, bg_cover_amt, bg_blur_rad,
		};
	xsdk_gpu_set_pixel_constants(0, bg_pc, 2);
	if (ui->art_ready)
		xsdk_gpu_set_texture(0, &ui->art_tex, &ui->art_sampler);
	xsdk_gpu_set_vertices(0, ui->bg_quad_addr, STATIC_QUAD_BYTES);
	xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, 4);

	// Pass 2: Base SDF Rounded Glass UI
	const float to_clip[4] = {
		2.0f / (float)ui->width,
		-2.0f / (float)ui->height,
		-1.0f,
		1.0f,
	};
	if (base_verts > 0) {
		xsdk_gpu_set_blend(&ui->blend_alpha);
		xsdk_gpu_set_shaders(&ui->ui_vs, &ui->ui_ps);
		xsdk_built_shader_set_literals(&ui_frag);
		xsdk_gpu_set_vertex_constants(0, to_clip, 1);
		xsdk_gpu_set_vertices(0, ui->slot_addr[slot], base_verts * UI_STRIDE_BYTES);
		xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, base_verts);
	}

	// Pass 3: Album Cover / Spinning Vinyl Card
	if (ui->art_ready) {
		xsdk_gpu_set_blend(&ui->blend_alpha);
		xsdk_gpu_set_shaders(&ui->art_vs, &ui->art_ps);
		xsdk_built_shader_set_literals(&art_frag);
		xsdk_gpu_set_vertex_constants(0, to_clip, 1);
		const float art_pc[8] = {
			ar, ag, ab, ui->smooth_bass,
			audio->has_art ? 1.0f : 0.0f, wrap_angle_pi(app->vinyl_angle), 0.062f, is_playing ? 1.0f : 0.0f,
		};
		xsdk_gpu_set_pixel_constants(0, art_pc, 2);
		xsdk_gpu_set_texture(0, &ui->art_tex, &ui->art_sampler);
		xsdk_gpu_set_vertices(0, giant_art ? ui->art_quad_giant_addr : big_art ? ui->art_quad_big_addr : small_art ? ui->art_quad_small_addr : ui->art_quad_addr, STATIC_QUAD_BYTES);
		xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_STRIP, 4);
	}

	// ------------------------------------------------------------------
	// Pass 4: Smooth Anti-Aliased Proportional Typography (Noto Sans)
	// ------------------------------------------------------------------
	ui_font_begin_frame(ui->font);

	// 4A: Header Bar Text
	ui_font_draw(ui->font, UI_FONT_TITLE, 90.0f, 57.0f, 0xFFF8FAFC, "CELESTRINO 360");
	ui_font_draw_center(ui->font, UI_FONT_SMALL, 308.0f, 57.0f, accent_argb, "v1.6.6");

	float tx = 344.0f;
	for (int d = 0; d < browser->drive_count && d < 4; d++) {
		bool active = (d == browser->active_drive);
		uint32_t col = active ? 0xFFFFFFFF : 0xFF94A3B8;
		ui_font_draw_center(ui->font, UI_FONT_BODY, tx + 43.0f, 57.0f, col, ui_drive_display(browser->drives[d].label));
		tx += 94.0f;
	}
	if (browser->drive_count == 0) {
		ui_font_draw(ui->font, UI_FONT_BODY, 348.0f, 57.0f, 0xFFF59E0B, ui_t("Nenhum USB detectado","No USB detected"));
	}

	// Header Wi-Fi / DLNA / FTP status pill text
	char net_pill[56];
	if (app->web_cast.running && app->web_cast.has_ip) {
		snprintf(net_pill, sizeof(net_pill), "Wi-Fi %s:%u", app->web_cast.ip_str, (unsigned)app->web_cast.port);
		char net_fit[48];
		ui_font_fit(UI_FONT_SMALL, net_pill, net_fit, sizeof(net_fit), 172.0f);
		ui_font_draw(ui->font, UI_FONT_SMALL, 752.0f, 57.0f, 0xFFDCFCE7, net_fit);
	} else if (app->ftp.running && app->ftp.has_ip) {
		if (app->ftp.port != 21)
			snprintf(net_pill, sizeof(net_pill), "FTP %s:%u", app->ftp.ip_str, (unsigned)app->ftp.port);
		else
			snprintf(net_pill, sizeof(net_pill), "FTP %s", app->ftp.ip_str);
		char net_fit[48];
		ui_font_fit(UI_FONT_SMALL, net_pill, net_fit, sizeof(net_fit), 172.0f);
		ui_font_draw(ui->font, UI_FONT_SMALL, 752.0f, 57.0f, 0xFFDCFCE7, net_fit);
	} else if (app->web_cast.running || app->ftp.running) {
		ui_font_draw(ui->font, UI_FONT_SMALL, 752.0f, 57.0f, 0xFFFEF3C7, ui_t("Wi-Fi · Aguardando IP","Wi-Fi · Waiting for IP"));
	} else {
		ui_font_draw(ui->font, UI_FONT_SMALL, 752.0f, 57.0f, 0xFF94A3B8, ui_t("Celular/Wi-Fi (BACK)","Phone/Wi-Fi (BACK)"));
	}

	char hdr_buf[64];
	char eq_fit[48];
	snprintf(hdr_buf, sizeof(hdr_buf), "EQ · %s", ui_eq_name(audio->eq_preset));
	ui_font_fit(UI_FONT_BODY, hdr_buf, eq_fit, sizeof(eq_fit), 152.0f);
	ui_font_draw_center(ui->font, UI_FONT_BODY, 1023.0f, 57.0f, audio->eq_preset > 0 ? 0xFFFFFFFF : 0xFFE2E8F0, eq_fit);

	snprintf(hdr_buf, sizeof(hdr_buf), "Vol %d%%", (int)(audio->volume * 100.0f + 0.5f));
	ui_font_draw_center(ui->font, UI_FONT_BODY, 1168.0f, 57.0f, 0xFFE2E8F0, hdr_buf);

	// 5 Tab Labels
	for (int t = 0; t < VIEW_MODE_COUNT; t++) {
		float tab_cx = 56.0f + (float)t * (tab_w + tab_gap) + tab_w * 0.5f;
		bool active = ((int)browser->view_mode == t);
		ui_font_draw_center(ui->font, active ? UI_FONT_SEMIBOLD : UI_FONT_BODY,
			tab_cx, tab_y + tab_h * 0.5f, active ? 0xFFFFFFFF : 0xFF94A3B8,
			ui_view_label((int)t));
	}

	// Breadcrumb sub-header text
	char path_raw[160];
	if (browser->view_mode == VIEW_FOLDERS) {
		if (browser->current_dir[0])
			snprintf(path_raw, sizeof(path_raw), "%s", browser->current_dir);
		else
			snprintf(path_raw, sizeof(path_raw), ui_t("Sem unidade ativa","No active drive"));
	} else if (browser->view_mode == VIEW_ALL_SONGS) {
		if (browser->scanner.active)
			snprintf(path_raw, sizeof(path_raw), ui_t("Escaneando USB… (%d músicas)","Scanning USB… (%d songs)"), item_count);
		else
			snprintf(path_raw, sizeof(path_raw), ui_t("Biblioteca Completa","Full Library"));
	} else if (browser->view_mode == VIEW_ARTISTS) {
		if (browser->in_group)
			snprintf(path_raw, sizeof(path_raw), "Artista · %s", browser->active_group);
		else if (indexing && idx_total > 0)
			snprintf(path_raw, sizeof(path_raw), ui_t("Organizando artistas… (%d/%d)","Organizing artists… (%d/%d)"), idx_done, idx_total);
		else if (indexing)
			snprintf(path_raw, sizeof(path_raw), "Escaneando USB… (%d músicas)", idx_done);
		else
			snprintf(path_raw, sizeof(path_raw), ui_t("Separado por Artistas","Sorted by Artists"));
	} else if (browser->view_mode == VIEW_GENRES) {
		if (browser->in_group)
			snprintf(path_raw, sizeof(path_raw), "Ritmo · %s", browser->active_group);
		else if (indexing && idx_total > 0)
			snprintf(path_raw, sizeof(path_raw), ui_t("Organizando ritmos… (%d/%d)","Organizing genres… (%d/%d)"), idx_done, idx_total);
		else if (indexing)
			snprintf(path_raw, sizeof(path_raw), "Escaneando USB… (%d músicas)", idx_done);
		else
			snprintf(path_raw, sizeof(path_raw), ui_t("Separado por Ritmos","Sorted by Genres"));
	} else {
		if (browser->in_group)
			snprintf(path_raw, sizeof(path_raw), "Playlist · %s", browser->active_group);
		else
			snprintf(path_raw, sizeof(path_raw), ui_t("Suas Playlists (salvas no USB)","Your Playlists (saved on USB)"));
	}
	char path_fit[128];
	ui_font_fit(UI_FONT_SMALL, path_raw, path_fit, sizeof(path_fit), 540.0f);
	ui_font_draw(ui->font, UI_FONT_SMALL, 66.0f, 154.0f, 0xFFCBD5E1, path_fit);

	char count_str[32];
	if (browser->view_mode == VIEW_PLAYLISTS && !browser->in_group)
		snprintf(count_str, sizeof(count_str), ui_t("%d listas","%d lists"), browser->playlists.count);
	else
		snprintf(count_str, sizeof(count_str), ui_t("%d itens","%d items"), item_count);
	ui_font_draw_right(ui->font, UI_FONT_SMALL, 706.0f, 154.0f, 0xFF94A3B8, count_str);

	// Flush unscissored header/tab text before setting list scissor
	ui_font_flush(ui->font, ui->width, ui->height);

	// 4B: Left Panel Rows (clipped via scissor)
	xsdk_gpu_set_scissor(54, 169, 650, 444);
	if (item_count == 0) {
		if (indexing) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 384.0f, 350.0f, 0xFFE2E8F0, ui_t("Organizando biblioteca do USB…","Organizing USB library…"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 384.0f, 382.0f, 0xFF94A3B8, ui_t("Na próxima vez abrirá instantaneamente!","Next time it will open instantly!"));
		} else if (browser->view_mode == VIEW_PLAYLISTS && browser->in_group) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 384.0f, 338.0f, 0xFFE2E8F0, ui_t("Esta playlist está vazia","This playlist is empty"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 384.0f, 370.0f, 0xFF94A3B8, ui_t("Aperte Y em música, pasta, artista ou ritmo","Press Y on a song, folder, artist or genre"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 384.0f, 398.0f, accent_argb, ui_t("para adicionar músicas aqui!","to add songs here!"));
		} else {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 384.0f, 332.0f, 0xFFE2E8F0, ui_t("Nenhuma música encontrada aqui","No songs found here"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 384.0f, 364.0f, 0xFF94A3B8, ui_t("Suporta MP3, FLAC, WAV e OGG · Envie pelo celular via BACK","Supports MP3, FLAC, WAV and OGG · Send from your phone via BACK"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 384.0f, 394.0f, accent_argb, ui_t("D-Pad Esq/Dir: Trocar aba   ·   LB/RB: Trocar unidade","D-Pad Left/Right: Switch tab   ·   LB/RB: Switch drive"));
		}
	} else {
		for (int r = 0; r < UI_VISIBLE_ROWS; r++) {
			int idx = browser->scroll_top + r;
			if (idx >= item_count)
				break;
			const BrowserEntry *e = &items[idx];
			float ry_mid = list_y0 + (float)r * row_h + (row_h - 4.0f) * 0.5f;
			bool selected = (idx == browser->cursor);
			bool playing_here = (e->kind == ENTRY_TRACK && audio->current_path[0] && strcmp(e->path, audio->current_path) == 0);

			if (playing_here)
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 76.0f, ry_mid, accent_argb, "►");
			else if (e->kind == ENTRY_DIR)
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 76.0f, ry_mid, 0xFFF59E0B, "»");
			else if (e->kind == ENTRY_NEW_PLAYLIST)
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 76.0f, ry_mid, 0xFFFBBF24, "+");
			else if (e->kind == ENTRY_ARTIST || e->kind == ENTRY_GENRE || e->kind == ENTRY_PLAYLIST)
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 76.0f, ry_mid, selected ? 0xFFFFFFFF : accent_argb, "»");
			else
				ui_font_draw_center(ui->font, UI_FONT_BODY, 76.0f, ry_mid, selected ? 0xFFFFFFFF : 0xFF64748B, "•");

			UiFontStyle row_style = (selected || playing_here) ? UI_FONT_SEMIBOLD : UI_FONT_BODY;
			char name_fit[128];
			ui_font_fit(row_style, e->name, name_fit, sizeof(name_fit), 530.0f);
			uint32_t name_col = playing_here ? accent_argb
			                  : (e->kind == ENTRY_NEW_PLAYLIST) ? 0xFFFDE68A
			                  : (selected ? 0xFFFFFFFF : 0xFFCBD5E1);
			ui_font_draw(ui->font, row_style, 92.0f, ry_mid, name_col, name_fit);

			char badge_buf[16];
			const char *badge = badge_buf;
			if (e->kind == ENTRY_DIR) {
				badge = ui_t("PASTA","FOLDER");
			} else if (e->kind == ENTRY_NEW_PLAYLIST) {
				badge = "+NOVO";
			} else if (e->kind == ENTRY_ARTIST || e->kind == ENTRY_GENRE || e->kind == ENTRY_PLAYLIST) {
				snprintf(badge_buf, sizeof(badge_buf), "%d", e->item_count);
			} else {
				badge = browser_format_label(e->format);
			}
			ui_font_draw_center(ui->font, UI_FONT_SMALL, 663.0f, ry_mid, selected ? 0xFFFFFFFF : 0xFFCBD5E1, badge);
		}
	}
	ui_font_flush(ui->font, ui->width, ui->height);

	// 4C: Right Panel Now Playing Metadata (clipped via scissor)
	const float title_y = giant_art ? 478.0f : big_art ? 422.0f : small_art ? 320.0f : 402.0f;
	const float sub_y   = giant_art ? 500.0f : big_art ? 444.0f : small_art ? 343.0f : 425.0f;
	const float tech_ty = giant_art ? 523.0f : big_art ? 467.0f : small_art ? 365.0f : 450.0f;
	xsdk_gpu_set_scissor(758, giant_art ? 466 : big_art ? 410 : small_art ? 308 : 388, 466, giant_art ? 70 : big_art ? 70 : small_art ? 76 : 76);
	const char *title_src = audio->title[0] ? audio->title : ui_t("Celestrino 360 Pronto","Celestrino 360 Ready");
	float title_w = ui_font_measure(UI_FONT_TITLE, title_src);
	if (title_w <= 446.0f) {
		ui_font_draw_center(ui->font, UI_FONT_TITLE, 991.0f, title_y, 0xFFFFFFFF, title_src);
	} else {
		float overflow = title_w - 432.0f;
		float cycle = fmodf(app->time_sec * 34.0f, overflow + 140.0f);
		float shift = (cycle < 50.0f) ? 0.0f : (cycle - 50.0f);
		if (shift > overflow) shift = overflow;
		ui_font_draw(ui->font, UI_FONT_TITLE, 774.0f - shift, title_y, 0xFFFFFFFF, title_src);
	}

	char sub_line[200];
	if (audio->state == AUDIO_STATE_ERROR && audio->error_msg[0]) {
		snprintf(sub_line, sizeof(sub_line), "%s", audio->error_msg);
	} else if (audio->state == AUDIO_STATE_STOPPED && !audio->current_path[0]) {
		snprintf(sub_line, sizeof(sub_line), ui_t("Bem-vindo, João Vitor! Escolha uma música","Welcome, João Vitor! Pick a song"));
	} else if (audio->album[0]) {
		snprintf(sub_line, sizeof(sub_line), "%s · %s", audio->artist, audio->album);
	} else {
		snprintf(sub_line, sizeof(sub_line), "%s", audio->artist);
	}
	char sub_fit[128];
	ui_font_fit(UI_FONT_BODY, sub_line, sub_fit, sizeof(sub_fit), 446.0f);
	uint32_t sub_col = (audio->state == AUDIO_STATE_ERROR) ? 0xFFF87171 : 0xFF94A3B8;
	ui_font_draw_center(ui->font, UI_FONT_BODY, 991.0f, sub_y, sub_col, sub_fit);

	char tech_line[128];
	if (audio->state == AUDIO_STATE_LOADING) {
		snprintf(tech_line, sizeof(tech_line), "%s",
			audio->is_live_stream ? ui_t("Conectando stream Wi-Fi…","Connecting Wi-Fi stream…") : ui_t("Carregando USB em alta velocidade…","Loading USB at high speed…"));
	} else if (audio->format != AUDIO_FMT_NONE && audio->sample_rate > 0) {
		if (audio->is_live_stream && audio->source_label[0]) {
			snprintf(tech_line, sizeof(tech_line), "%s · %s · %.1f kHz · Buffer %d%%",
				audio->source_label, browser_format_label(audio->format),
				(double)audio->sample_rate / 1000.0, audio->buffer_fill_pct);
		} else if (audio->genre[0] && strcmp(audio->genre, "Outros") != 0 && strncmp(audio->genre, "Sem Ritmo", 9) != 0) {
			char g_fit[40];
			ui_font_fit(UI_FONT_SMALL, audio->genre, g_fit, sizeof(g_fit), 130.0f);
			snprintf(tech_line, sizeof(tech_line), "%s · %s · %.1f kHz · RAM %d%%",
				browser_format_label(audio->format), g_fit,
				(double)audio->sample_rate / 1000.0, audio->buffer_fill_pct);
		} else {
			snprintf(tech_line, sizeof(tech_line), "%s · %.1f kHz · Buffer RAM %d%%",
				browser_format_label(audio->format), (double)audio->sample_rate / 1000.0, audio->buffer_fill_pct);
		}
	} else {
		snprintf(tech_line, sizeof(tech_line), ui_t("USB · Playlists · Celular Wi-Fi · DLNA · FTP","USB · Playlists · Phone Wi-Fi · DLNA · FTP"));
	}
	char tech_fit[112];
	ui_font_fit(UI_FONT_SMALL, tech_line, tech_fit, sizeof(tech_fit), 416.0f);
	ui_font_draw_center(ui->font, UI_FONT_SMALL, 991.0f, tech_ty, 0xFFCBD5E1, tech_fit);
	ui_font_flush(ui->font, ui->width, ui->height);
	xsdk_gpu_set_scissor(0, 0, ui->width, ui->height);

	// 4D: Timestamps, Transport Controls, Personal Signature, and Bottom Control Bar
	char t_cur[24], t_tot[24];
	format_time_mmss(audio->position_sec, t_cur, sizeof(t_cur));
	if (audio->is_live_stream && audio->duration_sec <= 0.1)
		snprintf(t_tot, sizeof(t_tot), "%s", ui_t("AO VIVO","LIVE"));
	else
		format_time_mmss(audio->duration_sec, t_tot, sizeof(t_tot));
	ui_font_draw(ui->font, UI_FONT_SMALL, 770.0f, 553.0f, 0xFFCBD5E1, t_cur);
	ui_font_draw_right(ui->font, UI_FONT_SMALL, 1212.0f, 553.0f,
		(audio->is_live_stream && audio->duration_sec <= 0.1) ? 0xFF86EFAC : 0xFF94A3B8, t_tot);

	const char *play_lbl = (audio->state == AUDIO_STATE_PLAYING) ? ui_t("► TOCANDO","► PLAYING")
	                     : (audio->state == AUDIO_STATE_PAUSED)  ? ui_t("II PAUSADO","II PAUSED")
	                     : (audio->state == AUDIO_STATE_LOADING) ? ui_t("CARREGANDO","LOADING")
	                                                             : ui_t("PARADO","STOPPED");
	ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 991.0f, 582.0f, is_playing ? 0xFF041008 : 0xFFFFFFFF, play_lbl);

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 834.0f, 582.0f, app->shuffle ? 0xFFFFFFFF : 0xFF94A3B8,
		ui_t(app->shuffle ? "L3 Aleatório: ON" : "L3 Aleatório", app->shuffle ? "L3 Shuffle: ON" : "L3 Shuffle"));

	const char *rep_lbl = (app->repeat_mode == 2) ? ui_t("R3 Repetir: 1","R3 Repeat: 1")
	                    : (app->repeat_mode == 1) ? ui_t("R3 Rep: Tudo","R3 Rep: All")
	                                              : ui_t("R3 Repetir","R3 Repeat");
	ui_font_draw_center(ui->font, UI_FONT_SMALL, 1148.0f, 582.0f, app->repeat_mode > 0 ? 0xFFFFFFFF : 0xFF94A3B8, rep_lbl);

	// Personal owner signature
	ui_font_draw_center(ui->font, UI_FONT_SMALL, 991.0f, 609.0f, 0xFF94A3B8, ui_t("Edição · João Vitor Celestrino","Edition · João Vitor Celestrino"));

	// Bottom Xbox 360 control bar labels
	ui_font_draw_center(ui->font, UI_FONT_SMALL, 70.0f, 658.0f, 0xFF041008, "A");
	ui_font_draw(ui->font, UI_FONT_BODY, 88.0f, 658.0f, 0xFFE2E8F0, ui_t("Tocar","Play"));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 156.0f, 658.0f, 0xFFFFFFFF, "B");
	ui_font_draw(ui->font, UI_FONT_BODY, 174.0f, 658.0f, 0xFFE2E8F0, ui_t("Voltar","Back"));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 250.0f, 658.0f, 0xFFFFFFFF, "X");
	ui_font_draw(ui->font, UI_FONT_BODY, 268.0f, 658.0f, 0xFFE2E8F0, ui_t("Pausar","Pause"));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 348.0f, 658.0f, 0xFF1A1200, "Y");
	ui_font_draw(ui->font, UI_FONT_BODY, 366.0f, 658.0f, 0xFFE2E8F0, get_y_button_label(browser));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 491.0f, 658.0f, 0xFFFFFFFF, "D-PAD");
	ui_font_draw(ui->font, UI_FONT_BODY, 524.0f, 658.0f, 0xFFE2E8F0, ui_t("Abas","Tabs"));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 606.0f, 658.0f, 0xFFFFFFFF, "LT/RT");
	ui_font_draw(ui->font, UI_FONT_BODY, 638.0f, 658.0f, 0xFFE2E8F0, ui_t("Faixa","Track"));

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 720.0f, 658.0f, 0xFFFFFFFF, "LB/RB");
	ui_font_draw(ui->font, UI_FONT_BODY, 752.0f, 658.0f, 0xFFE2E8F0, "Drive");

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 823.0f, 658.0f, 0xFFFFFFFF, "RS");
	ui_font_draw(ui->font, UI_FONT_BODY, 844.0f, 658.0f, 0xFFE2E8F0, "Vol/Seek");

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 959.0f, 658.0f, 0xFFFFFFFF, "START");
	ui_font_draw(ui->font, UI_FONT_BODY, 992.0f, 658.0f, 0xFFE2E8F0, "EQ");

	ui_font_draw_center(ui->font, UI_FONT_SMALL, 1065.0f, 658.0f, 0xFF041008, "BACK");
	ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 1096.0f, 658.0f, 0xFFFFFFFF, ui_t("QR / Karaokê","QR / Karaoke"));

	// Flush all base text BEFORE drawing modal scrim / cards so modals cleanly cover base text!
	ui_font_flush(ui->font, ui->width, ui->height);

	// ------------------------------------------------------------------
	// Pass 5: Overlay Quads (Modal Scrim + Dialog Card + Toast) & Overlay Text
	// ------------------------------------------------------------------
	if (overlay_verts > 0) {
		xsdk_gpu_set_blend(&ui->blend_alpha);
		xsdk_gpu_set_shaders(&ui->ui_vs, &ui->ui_ps);
		xsdk_built_shader_set_literals(&ui_frag);
		xsdk_gpu_set_vertex_constants(0, to_clip, 1);
		xsdk_gpu_set_vertices(0, ui->slot_addr[slot] + base_verts * UI_STRIDE_BYTES, overlay_verts * UI_STRIDE_BYTES);
		xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, overlay_verts);
	}

	if (app->modal_mode == UI_MODAL_ADD_PLAYLIST) {
		ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 150.0f, 0xFFFFFFFF, ui_t("ADICIONAR À PLAYLIST","ADD TO PLAYLIST"));

		int sc = app->modal_pl_scope_count;
		if (sc > 3) sc = 3;
		if (sc > 1) {
			const float mx = 340.0f, mw = 600.0f, gap = 8.0f;
			const float total_w = mw - 44.0f;
			const float pw = (total_w - gap * (float)(sc - 1)) / (float)sc;
			for (int i = 0; i < sc; i++) {
				float pcx = mx + 22.0f + (float)i * (pw + gap) + pw * 0.5f;
				bool active = (i == app->modal_pl_scope_idx);
				char sfit[40];
				ui_font_fit(active ? UI_FONT_SEMIBOLD : UI_FONT_SMALL, app->modal_pl_scope_labels[i], sfit, sizeof(sfit), pw - 12.0f);
				ui_font_draw_center(ui->font, active ? UI_FONT_SEMIBOLD : UI_FONT_SMALL, pcx, 194.0f,
					active ? 0xFFFFFFFF : 0xFF94A3B8, sfit);
			}
		}

		char sub_m[128];
		ui_font_fit(UI_FONT_BODY, app->modal_target_label, sub_m, sizeof(sub_m), 548.0f);
		ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, sc > 1 ? 228.0f : 196.0f, 0xFFCBD5E1, sub_m);

		int m_total = browser->playlists.count + 1;
		const float m_y0 = 252.0f;
		const float m_rh = 44.0f;
		for (int r = 0; r < UI_MODAL_VISIBLE_ROWS; r++) {
			int idx = app->modal_scroll + r;
			if (idx >= m_total)
				break;
			float ry_mid = m_y0 + (float)r * m_rh + (m_rh - 6.0f) * 0.5f;
			bool sel = (idx == app->modal_cursor);
			if (idx == 0) {
				ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 380.0f, ry_mid, 0xFFFDE68A, ui_t("+ Criar Nova Playlist…","+ Create New Playlist…"));
			} else {
				const Playlist *pl = &browser->playlists.lists[idx - 1];
				char pl_fit[96];
				ui_font_fit(sel ? UI_FONT_SEMIBOLD : UI_FONT_BODY, pl->name, pl_fit, sizeof(pl_fit), 400.0f);
				ui_font_draw(ui->font, sel ? UI_FONT_SEMIBOLD : UI_FONT_BODY, 380.0f, ry_mid, sel ? 0xFFFFFFFF : 0xFFCBD5E1, pl_fit);
				char cnt_buf[24];
				snprintf(cnt_buf, sizeof(cnt_buf), ui_t("%d faixas","%d tracks"), pl->track_count);
				ui_font_draw_right(ui->font, UI_FONT_SMALL, 902.0f, ry_mid, sel ? accent_argb : 0xFF94A3B8, cnt_buf);
			}
		}
		ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 574.0f, 0xFFCBD5E1,
			sc > 1 ? ui_t("A: Adicionar   ·   X ou D-Pad: Trocar seleção   ·   B: Cancelar","A: Add   ·   X or D-Pad: Switch selection   ·   B: Cancel")
			       : ui_t("A: Adicionar    ·    B: Cancelar","A: Add    ·    B: Cancel"));
	} else if (app->modal_mode == UI_MODAL_CONFIRM_DELETE) {
		ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 278.0f, 0xFFFCA5A5, ui_t("EXCLUIR PLAYLIST?","DELETE PLAYLIST?"));
		char sub_m[128];
		ui_font_fit(UI_FONT_SEMIBOLD, app->modal_target_label, sub_m, sizeof(sub_m), 430.0f);
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 316.0f, 0xFFFFFFFF, sub_m);
		ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 348.0f, 0xFF94A3B8, ui_t("As músicas do USB não serão apagadas.","Songs on USB will not be deleted."));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 536.0f, 418.0f, 0xFFFFFFFF, ui_t("A · Excluir","A · Delete"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 744.0f, 418.0f, 0xFFE2E8F0, ui_t("B · Cancelar","B · Cancel"));
		} else if (app->modal_mode == UI_MODAL_CONFIRM_DUPLICATE) {
			const char *title = (app->modal_dup_count > 1)
				? ui_t("MÚSICAS REPETIDAS NA PLAYLIST","DUPLICATE SONGS IN PLAYLIST")
				: ui_t("MÚSICA REPETIDA NA PLAYLIST","DUPLICATE SONG IN PLAYLIST");
			ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 254.0f, 0xFFFDE68A, title);

			char line1[140];
			if (app->modal_dup_total <= 1) {
				snprintf(line1, sizeof(line1), ui_t("\"%s\" já está em %s.","\"%s\" is already in %s."),
					app->modal_target_label, app->modal_dup_pl_name);
			} else {
				snprintf(line1, sizeof(line1), ui_t("%d de %d músicas já estão na playlist \"%s\".","%d of %d songs are already in playlist \"%s\"."),
					app->modal_dup_count, app->modal_dup_total, app->modal_dup_pl_name);
			}
			char l1_fit[128];
			ui_font_fit(UI_FONT_SEMIBOLD, line1, l1_fit, sizeof(l1_fit), 600.0f);
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 298.0f, 0xFFFFFFFF, l1_fit);

			const char *line2 = (app->modal_dup_total > app->modal_dup_count)
				? ui_t("Quer deixar cada música tocando só 1 vez ou manter repetidas também?","Play each song only once or keep duplicates too?")
				: ui_t("Deseja manter ela repetida na playlist ou tocar só 1 vez?","Keep it duplicated or play only once?");
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 332.0f, 0xFFCBD5E1, line2);

			const char *line3 = (app->modal_dup_total > app->modal_dup_count)
				? ui_t("(Escolhendo 'Só tocar 1 vez', as músicas novas ainda serão adicionadas)","(Choosing 'Play only once', new songs will still be added)")
				: ui_t("(Você pode escolher livremente antes de salvar)","(You can choose freely before saving)");
			ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 360.0f, 0xFF94A3B8, line3);

			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 450.0f, 422.0f, 0xFF041008, ui_t("A · Só tocar 1 vez","A · Play only once"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 688.0f, 422.0f, 0xFFFFFFFF, ui_t("X · Manter repetida","X · Keep duplicates"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 878.0f, 422.0f, 0xFFE2E8F0, "B · Cancelar");
		} else if (app->modal_mode == UI_MODAL_FTP_GUIDE) {
		// Header
		ui_font_draw(ui->font, UI_FONT_TITLE, 176.0f, 124.0f, 0xFFFFFFFF, ui_t("FTP, CAPAS & VISUAL","FTP, COVERS & VISUAL"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 568.0f, 124.0f, 0xFFFFFFFF, ui_t("LT · Celular & QR","LT · Phone & QR"));
		char lay_pill[48];
		snprintf(lay_pill, sizeof(lay_pill), "%s: %s", ui_t("Visual","Layout"), ui_layout_mode_label(app->layout_mode));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 789.0f, 124.0f, 0xFFFFFFFF, lay_pill);
		const char *st_pill = !app->ftp.running ? ui_t("● DESLIGADO","● OFF")
		                    : app->ftp.transferring ? ui_t("● RECEBENDO","● RECEIVING")
		                    : app->ftp.has_ip ? ui_t("● FTP ATIVO","● FTP ON")
		                                      : ui_t("● SEM IP","● NO IP");
		uint32_t st_col = !app->ftp.running ? 0xFF94A3B8
		                : app->ftp.has_ip ? 0xFF86EFAC
		                                  : 0xFFFDE68A;
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1014.0f, 124.0f, st_col, st_pill);

		// Left card: Connection details
		ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 194.0f, 182.0f, 0xFFE2E8F0, ui_t("DADOS PARA CONECTAR NO CELULAR","PHONE CONNECTION DATA"));

		ui_font_draw(ui->font, UI_FONT_SMALL, 210.0f, 224.0f, 0xFF94A3B8, ui_t("ENDEREÇO / HOST (IP DO XBOX)","ADDRESS / HOST (XBOX IP)"));
		if (app->ftp.running && app->ftp.has_ip) {
			ui_font_draw(ui->font, UI_FONT_TITLE, 210.0f, 255.0f, accent_argb, app->ftp.ip_str);
		} else if (app->ftp.running) {
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 210.0f, 255.0f, 0xFFFDE68A, ui_t("Conecte o Xbox no Wi-Fi ou Cabo","Connect Xbox to Wi-Fi or Cable"));
		} else {
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 210.0f, 255.0f, 0xFFCBD5E1, ui_t("Aperte A para ligar o FTP","Press A to turn FTP on"));
		}

		// Port & Credentials
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 309.0f, 0xFF94A3B8, ui_t("PORTA","PORT"));
		char port_buf[16];
		snprintf(port_buf, sizeof(port_buf), "%u", (unsigned)(app->ftp.port ? app->ftp.port : 21));
		ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 208.0f, 333.0f, 0xFFFFFFFF, port_buf);

		ui_font_draw(ui->font, UI_FONT_SMALL, 332.0f, 309.0f, 0xFF94A3B8, ui_t("USUÁRIO E SENHA","USER AND PASSWORD"));
		ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 332.0f, 333.0f, 0xFFFFFFFF, ui_t("xbox / xbox  (ou Anônimo)","xbox / xbox  (or Anonymous)"));

		// Live status box
		char st_line[112];
		ui_font_fit(UI_FONT_BODY, app->ftp.status_text, st_line, sizeof(st_line), 344.0f);
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 380.0f, 0xFF94A3B8, ui_t("STATUS AO VIVO","LIVE STATUS"));
		ui_font_draw(ui->font, UI_FONT_BODY, 208.0f, 403.0f, 0xFFE2E8F0, st_line);

		char rx_line[112];
		if (app->ftp.files_uploaded > 0) {
			char nm_fit[64];
			ui_font_fit(UI_FONT_SMALL, app->ftp.last_uploaded_name, nm_fit, sizeof(nm_fit), 190.0f);
			snprintf(rx_line, sizeof(rx_line), ui_t("Recebidos: %u · Último: %s","Received: %u · Last: %s"),
				(unsigned)app->ftp.files_uploaded, nm_fit);
		} else {
			snprintf(rx_line, sizeof(rx_line), ui_t("Nenhum arquivo enviado nesta sessão","No file sent this session"));
		}
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 427.0f, accent_argb, rx_line);

		// Folder tip box
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 474.0f, 0xFF93C5FD, ui_t("ONDE SALVAR PELO CELULAR:","WHERE TO SAVE FROM YOUR PHONE:"));
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 495.0f, 0xFFE2E8F0, ui_t("• Músicas: pasta /USB1/ (ou qualquer subpasta)","• Songs: /USB1/ folder (or any subfolder)"));
		ui_font_draw(ui->font, UI_FONT_SMALL, 208.0f, 514.0f, 0xFFE2E8F0, ui_t("• Capas: imagens JPG/PNG em /USB1/Capas/","• Covers: JPG/PNG images in /USB1/Capas/"));

		// Right card: 5 clear numbered steps for Android
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 622.0f, 180.0f, 0xFFE2E8F0, ui_t("PASSO A PASSO NO CELULAR (FTP)","STEP BY STEP ON YOUR PHONE (FTP)"));

			const char *const step_l1[4] = {
				ui_t("Aperte A para LIGAR o servidor FTP.","Press A to turn the FTP server ON."),
				ui_t("Abra um app FTP (CX Explorador ou Solid).","Open an FTP app (CX Explorer or Solid)."),
				ui_t("Vá em Rede > FTP e digite o IP e a Porta.","Go to Network > FTP and enter the IP and Port."),
				ui_t("Envie os arquivos .MP3 para /USB1/.","Send .MP3 files to /USB1/."),
			};
			const char *const step_l2[4] = {
				ui_t("Deixe o celular no mesmo Wi-Fi do Xbox 360.","Keep your phone on the same Wi-Fi as the Xbox 360."),
				ui_t("No iPhone (iOS), use Documents ou Owlfiles.","On iPhone (iOS), use Documents or Owlfiles."),
				ui_t("Usuário xbox / senha xbox (ou Anônimo).","User xbox / password xbox (or Anonymous)."),
				ui_t("Capas: Y (Deezer online) ou LB (/USB1/Capas/).","Covers: Y (Deezer online) or LB (/USB1/Capas/)."),
			};

			for (int s = 0; s < 4; s++) {
				float sy = 198.0f + (float)s * 50.0f;
				char nbuf[4];
				snprintf(nbuf, sizeof(nbuf), "%d", s + 1);
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 634.0f, sy + 14.0f, 0xFFFFFFFF, nbuf);
				ui_font_draw(ui->font, UI_FONT_BODY, 656.0f, sy + 8.0f, 0xFFF8FAFC, step_l1[s]);
				ui_font_draw(ui->font, UI_FONT_SMALL, 656.0f, sy + 28.0f, 0xFF94A3B8, step_l2[s]);
			}

			// Highlighted MP3 download tutorial box
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 632.0f, 424.0f, 0xFFFDE68A, ui_t("COMO BAIXAR MÚSICAS EM MP3 NO CELULAR","HOW TO DOWNLOAD MP3 SONGS ON YOUR PHONE"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 632.0f, 447.0f, 0xFFF8FAFC, ui_t("• Baixe o arquivo no formato MP3 direto no celular:","• Download the MP3 file directly on your phone:"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 632.0f, 467.0f, 0xFFE2E8F0, ui_t("• Android: apps Snaptube ou Muka Downloader (escolha MP3)","• Android: Snaptube or Muka Downloader apps (pick MP3)"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 632.0f, 487.0f, 0xFFE2E8F0, ui_t("• iPhone (Apple App Store): Documents, FileGet ou Total Files","• iPhone (Apple App Store): Documents, FileGet or Total Files"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 632.0f, 508.0f, 0xFF86EFAC, ui_t("• Depois envie os .MP3 para /USB1/ pelo FTP acima!","• Then send the .MP3 files to /USB1/ via FTP above!"));

		// Bottom Action Bar Labels
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 247.0f, 584.0f, 0xFF041008,
			app->ftp.running ? ui_t("A · Parar FTP","A · Stop FTP") : ui_t("A · Ligar FTP","A · Turn FTP on"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 404.0f, 584.0f, 0xFF1A1200, ui_t("Y · Capas Online","Y · Online Covers"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 555.0f, 584.0f, 0xFFFFFFFF, ui_t("LB · Capas USB","LB · USB Covers"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 701.0f, 584.0f, 0xFFFFFFFF, ui_t("RB · Layout","RB · Layout"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 838.0f, 584.0f, 0xFFFFFFFF, ui_t("X · Atualizar","X · Refresh"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 950.0f, 584.0f, 0xFFE2E8F0, ui_t("B · Fechar","B · Close"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1055.0f, 584.0f, 0xFFFCA5A5, ui_t("START · Sair","START · Exit"));
	} else if (app->modal_mode == UI_MODAL_COVER_PICKER) {
		ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 134.0f, 0xFFFFFFFF, ui_t("ESCOLHER CAPA DA MÚSICA","CHOOSE SONG COVER"));

		char tgt_raw[160], tgt_fit[128];
		if (app->cover_target_title[0])
			snprintf(tgt_raw, sizeof(tgt_raw), ui_t("Alvo: %s","Target: %s"), app->cover_target_title);
		else
			snprintf(tgt_raw, sizeof(tgt_raw), ui_t("Selecione ou toque uma música primeiro","Select or play a song first"));
		ui_font_fit(UI_FONT_BODY, tgt_raw, tgt_fit, sizeof(tgt_fit), 760.0f);
		ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 166.0f, accent_argb, tgt_fit);

		if (app->cover_count == 0) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 326.0f, 0xFFE2E8F0,
				ui_t("Nenhuma imagem JPG ou PNG encontrada ainda","No JPG or PNG image found yet"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 360.0f, 0xFF94A3B8,
				ui_t("Envie capas pelo celular via FTP para /USB1/Capas/ (ou para a pasta do álbum)","Send covers from your phone via FTP to /USB1/Capas/ (or the album folder)"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 392.0f, accent_argb,
				ui_t("Depois aperte Y para recarregar esta lista!","Then press Y to reload this list!"));
		} else {
			const float cy0 = 196.0f;
			const float crh = 46.0f;
			for (int r = 0; r < UI_COVER_VISIBLE_ROWS; r++) {
				int idx = app->modal_scroll + r;
				if (idx >= app->cover_count)
					break;
				const UiCoverCandidate *cv = &app->covers[idx];
				float ry_mid = cy0 + (float)r * crh + (crh - 6.0f) * 0.5f;
				bool sel = (idx == app->modal_cursor);
				char nm_fit[112];
				UiFontStyle st = sel ? UI_FONT_SEMIBOLD : UI_FONT_BODY;
				ui_font_fit(st, cv->name, nm_fit, sizeof(nm_fit), 650.0f);
				ui_font_draw(ui->font, st, 264.0f, ry_mid, sel ? 0xFFFFFFFF : 0xFFCBD5E1, nm_fit);
				ui_font_draw_center(ui->font, UI_FONT_SMALL, 979.0f, ry_mid, sel ? 0xFFFFFFFF : 0xFFCBD5E1, cv->source);
			}
			}

			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 337.0f, 565.0f, 0xFF041008, ui_t("A · Nesta Música","A · This Song"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 530.0f, 565.0f, 0xFFFFFFFF, ui_t("X · Pasta Toda","X · Whole Folder"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 697.0f, 565.0f, 0xFF1A1200, ui_t("Y · Atualizar","Y · Refresh"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 847.0f, 565.0f, 0xFFFFFFFF, ui_t("RB · Online","RB · Online"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 983.0f, 565.0f, 0xFFE2E8F0, ui_t("B · Voltar","B · Back"));
	} else if (app->modal_mode == UI_MODAL_ONLINE_COVER) {
		ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 118.0f, 0xFFFFFFFF, ui_t("BAIXAR CAPAS DA INTERNET (DEEZER)","DOWNLOAD COVERS FROM THE INTERNET (DEEZER)"));

		char sub_raw[200], sub_fit[144];
		if (app->cover_target_title[0] && app->cover_net.query[0])
			snprintf(sub_raw, sizeof(sub_raw), ui_t("Alvo: %s   ·   Busca: \"%s\"","Target: %s   ·   Search: \"%s\""), app->cover_target_title, app->cover_net.query);
		else if (app->cover_target_title[0])
			snprintf(sub_raw, sizeof(sub_raw), ui_t("Alvo: %s","Target: %s"), app->cover_target_title);
		else
			snprintf(sub_raw, sizeof(sub_raw), ui_t("Selecione ou toque uma música para aplicar a capa baixada","Select or play a song to apply the downloaded cover"));
		ui_font_fit(UI_FONT_BODY, sub_raw, sub_fit, sizeof(sub_fit), 860.0f);
		ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 148.0f, accent_argb, sub_fit);

		// Status strip + Auto-Capas toggle
		char st_fit[112];
		const char *st_src = app->cover_net.last_error[0] ? app->cover_net.last_error : app->cover_net.status_text;
		ui_font_fit(UI_FONT_SMALL, st_src, st_fit, sizeof(st_fit), 556.0f);
		uint32_t st_c = app->cover_net.last_error[0] ? 0xFFFCA5A5
		              : (app->cover_net.state != COVER_NET_IDLE) ? 0xFFFDE68A
		                                                         : 0xFFE2E8F0;
		ui_font_draw(ui->font, UI_FONT_SMALL, 218.0f, 186.0f, st_c, st_fit);

		ui_font_draw_center(ui->font, UI_FONT_SMALL, 936.0f, 186.0f,
			app->auto_online_cover ? 0xFF86EFAC : 0xFFCBD5E1,
			app->auto_online_cover ? ui_t("LB · Auto-Capas: LIGADO","LB · Auto-Covers: ON") : ui_t("LB · Auto-Capas: DESLIGADO","LB · Auto-Covers: OFF"));

		if (app->cover_net.state == COVER_NET_SEARCHING) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 354.0f, 0xFFFDE68A,
				ui_t("Buscando capas no catálogo Deezer…","Searching covers in the Deezer catalog…"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 386.0f, 0xFF94A3B8,
				ui_t("Aguarde alguns segundos (a música continua tocando normalmente)","Wait a few seconds (music keeps playing normally)"));
		} else if (app->cover_net.state == COVER_NET_DOWNLOADING) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 354.0f, 0xFF86EFAC,
				ui_t("Baixando imagem HD (500x500) e salvando no USB…","Downloading HD image (500x500) and saving to USB…"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 386.0f, 0xFF94A3B8,
				ui_t("A capa vai aparecer automaticamente assim que terminar!","The cover will appear automatically when done!"));
		} else if (app->cover_net.result_count == 0) {
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 342.0f, 0xFFE2E8F0,
				ui_t("Nenhuma capa listada para esta busca","No cover listed for this search"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 374.0f, 0xFF94A3B8,
				ui_t("Aperte Y para digitar o nome da música, artista ou álbum no teclado do Xbox","Press Y to type the song, artist or album name on the Xbox keyboard"));
			ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 404.0f, accent_argb,
				ui_t("Dica: deixe Auto-Capas LIGADO para baixar capas automaticamente ao tocar!","Tip: keep Auto-Covers ON to download covers automatically while playing!"));
		} else {
			const float oy0 = 212.0f;
			const float orh = 46.0f;
			for (int r = 0; r < UI_COVER_VISIBLE_ROWS; r++) {
				int idx = app->modal_scroll + r;
				if (idx >= app->cover_net.result_count)
					break;
				const CoverNetResult *res = &app->cover_net.results[idx];
				float ry_mid = oy0 + (float)r * orh + (orh - 6.0f) * 0.5f;
				bool sel = (idx == app->modal_cursor);
				char line[180], fit[128];
				if (res->artist[0] && res->album[0] && strcasecmp(res->title, res->album) != 0)
					snprintf(line, sizeof(line), "%s  —  %s · %s", res->title, res->artist, res->album);
				else if (res->artist[0] && strcasecmp(res->title, res->artist) != 0)
					snprintf(line, sizeof(line), "%s  —  %s", res->title, res->artist);
				else
					snprintf(line, sizeof(line), "%s", res->title[0] ? res->title : res->artist);

				UiFontStyle st = sel ? UI_FONT_SEMIBOLD : UI_FONT_BODY;
				ui_font_fit(st, line, fit, sizeof(fit), 740.0f);
				ui_font_draw(ui->font, st, 222.0f, ry_mid, sel ? 0xFFFFFFFF : 0xFFCBD5E1, fit);
				ui_font_draw_center(ui->font, UI_FONT_SMALL, 1020.0f, ry_mid, sel ? 0xFFFFFFFF : 0xFFCBD5E1, res->badge);
			}
		}

		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 307.0f, 580.0f, 0xFF041008, ui_t("A · Baixar na Música","A · Download to Song"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 517.0f, 580.0f, 0xFFFFFFFF, ui_t("X · Baixar na Pasta","X · Download to Folder"));
		ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 713.0f, 580.0f, 0xFF1A1200, ui_t("Y · Digitar Busca","Y · Type Search"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 885.0f, 580.0f, 0xFFFFFFFF, ui_t("RB · Capas USB","RB · USB Covers"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1022.0f, 580.0f, 0xFFE2E8F0, "B · Voltar");
		} else if (app->modal_mode == UI_MODAL_PHONE_QR) {
				// Header
				ui_font_draw(ui->font, UI_FONT_TITLE, 122.0f, 96.0f, 0xFFFFFFFF, ui_t("CELULAR WI-FI · QR & KARAOKÊ","PHONE WI-FI · QR & KARAOKE"));
				const char *wst = !app->web_cast.running ? ui_t(ui_t("• WI-FI DESLIGADO","• WI-FI OFF"),"• WI-FI OFF")
				                : app->web_cast.has_ip   ? ui_t("• WI-FI + DLNA ON","• WI-FI + DLNA ON")
				                                         : ui_t("• AGUARDANDO IP","• WAITING FOR IP");
				uint32_t wcol = !app->web_cast.running ? 0xFF94A3B8
				              : app->web_cast.has_ip   ? 0xFF86EFAC
				                                       : 0xFFFDE68A;
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 702.0f, 96.0f, wcol, wst);
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 889.0f, 96.0f, 0xFFFBCFE8, ui_t("LT · Modo Karaokê","LT · Karaoke Mode"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1072.0f, 96.0f, 0xFFFFFFFF, ui_t("RT · FTP & Capas","RT · FTP & Covers"));

			// Left card: QR Code + URL + live counters
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 289.0f, 144.0f, 0xFFE2E8F0, ui_t("APONTE A CÂMERA DO CELULAR","POINT YOUR PHONE CAMERA"));

			if (!(app->web_cast.running && app->web_cast.has_ip && app->qr_valid && app->qr_code.size > 0)) {
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 289.0f, 276.0f, 0xFFFDE68A,
					app->web_cast.running ? ui_t("Aguardando rede do Xbox 360","Waiting for Xbox 360 network") : ui_t("Servidor Wi-Fi desligado","Wi-Fi server off"));
				ui_font_draw_center(ui->font, UI_FONT_BODY, 289.0f, 308.0f, 0xFFCBD5E1,
					app->web_cast.running ? ui_t("Conecte no Wi-Fi ou Cabo","Connect to Wi-Fi or Cable") : ui_t("Aperte A para ligar o Wi-Fi","Press A to turn Wi-Fi on"));
			}

			if (app->web_cast.running && app->web_cast.has_ip && app->web_cast.url_str[0]) {
				char ufit[48];
				ui_font_fit(UI_FONT_SEMIBOLD, app->web_cast.url_str, ufit, sizeof(ufit), 284.0f);
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 289.0f, 453.0f, accent_argb, ufit);
			} else {
				ui_font_draw_center(ui->font, UI_FONT_BODY, 289.0f, 453.0f, 0xFF94A3B8, "http://<IP-do-Xbox>:8080");
			}

			char ev_fit[64];
			const char *ev_src = app->web_cast.last_event[0] ? app->web_cast.last_event : ui_t("Pronto para conexões locais","Ready for local connections");
			ui_font_fit(UI_FONT_SMALL, ev_src, ev_fit, sizeof(ev_fit), 284.0f);
			ui_font_draw_center(ui->font, UI_FONT_SMALL, 289.0f, 496.0f, 0xFFE2E8F0, ev_fit);

			char cnt_line[80];
			snprintf(cnt_line, sizeof(cnt_line), ui_t("Streams: %u  ·  DLNA: %u  ·  Envios: %u","Streams: %u  ·  DLNA: %u  ·  Uploads: %u"),
				(unsigned)app->web_cast.cast_count,
				(unsigned)app->web_cast.dlna_count,
				(unsigned)app->web_cast.upload_count);
			ui_font_draw_center(ui->font, UI_FONT_SMALL, 289.0f, 518.0f, accent_argb, cnt_line);

			ui_font_draw_center(ui->font, UI_FONT_SMALL, 289.0f, 552.0f, 0xFF86EFAC,
				ui_t("0% Bluetooth · Livre p/ Rádio 360 e Nexus Play","0% Bluetooth · Free for Rádio 360 and Nexus Play"));

			// Right card: Step-by-step Brazilian Portuguese instructions
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 490.0f, 144.0f, 0xFFE2E8F0,
				ui_t("COMO USAR NO CELULAR (MESMO WI-FI DO XBOX 360)","HOW TO USE ON YOUR PHONE (SAME WI-FI AS XBOX 360)"));

			// Section 1: Browser Web App
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 512.0f, 184.0f, 0xFFFFFFFF, "1");
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 534.0f, 184.0f, 0xFFFFFFFF,
				ui_t("PAINEL NO NAVEGADOR (SEM INSTALAR APP)","BROWSER PANEL (NO APP INSTALL)"));
			ui_font_draw(ui->font, UI_FONT_BODY, 502.0f, 208.0f, 0xFFF8FAFC,
				ui_t("• Aponte a câmera para o QR Code (ou digite o link no Chrome/Safari).","• Point the camera at the QR Code (or type the link in Chrome/Safari)."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 230.0f, 0xFFCBD5E1,
				ui_t("• Controle: Play/Pausa, Volume, Trocar Faixas, 12 EQs e Layout visual.","• Remote: Play/Pause, Volume, Switch Tracks, 12 EQs and visual Layout."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 250.0f, 0xFFCBD5E1,
				ui_t("• Transmitir: toque MP3/FLAC/WAV direto do celular no Xbox ou rádio HTTP.","• Cast: play MP3/FLAC/WAV straight from your phone on Xbox, or HTTP radio."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 270.0f, 0xFF86EFAC,
					ui_t("• Aba Karaokê: use o microfone do celular ao vivo + letras (aperte LT aqui).","• Karaoke tab: use your phone mic live + lyrics (press LT here)."));

			// Section 2: Live Audio via DLNA/UPnP
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 512.0f, 326.0f, 0xFFFFFFFF, "2");
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 534.0f, 326.0f, 0xFFFFFFFF,
				ui_t("ÁUDIO AO VIVO DE APPS (YOUTUBE > XBOX VIA DLNA)","LIVE APP AUDIO (YOUTUBE > XBOX VIA DLNA)"));
			ui_font_draw(ui->font, UI_FONT_BODY, 502.0f, 350.0f, 0xFFF8FAFC,
				ui_t("• Instale AirMusic (áudio do Android) ou BubbleUPnP / Hi-Fi Cast.","• Install AirMusic (Android audio) or BubbleUPnP / Hi-Fi Cast."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 372.0f, 0xFFCBD5E1,
				ui_t("• Escolha a caixa DLNA/UPnP: \"Celestrino 360 (Xbox 360)\".","• Pick the DLNA/UPnP speaker: \"Celestrino 360 (Xbox 360)\"."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 392.0f, 0xFFCBD5E1,
				ui_t("• No AirMusic, aperte Iniciar e dê Play no YouTube, navegador ou player.","• In AirMusic, tap Start and press Play on YouTube, browser or player."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 412.0f, 0xFF93C5FD,
				ui_t("• Sem Bluetooth: funciona junto com Rádio 360 e Nexus Play normalmente.","• No Bluetooth: works alongside Rádio 360 and Nexus Play normally."));

			// Section 3: DRM Notice (Spotify / Netflix on non-rooted Android)
			ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 502.0f, 474.0f, 0xFFFDE68A,
				ui_t("AVISO SOBRE DRM (SPOTIFY E APPS PROTEGIDOS)","DRM WARNING (SPOTIFY AND PROTECTED APPS)"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 498.0f, 0xFFF8FAFC,
				ui_t("• Em Android sem root, apps com proteção DRM (como Spotify) podem","• On Android without root, DRM-protected apps (like Spotify) may"));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 517.0f, 0xFFF8FAFC,
				ui_t("  bloquear a captura de áudio pelo AirMusic (bloqueio do próprio app).","  block audio capture by AirMusic (the app itself blocks it)."));
			ui_font_draw(ui->font, UI_FONT_SMALL, 502.0f, 538.0f, 0xFF86EFAC,
				ui_t("• YouTube, rádios online e seus MP3/FLAC/WAV do celular funcionam livremente!","• YouTube, online radio and your phone MP3/FLAC/WAV files work freely!"));

			// Bottom action bar labels (y=612)
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 198.0f, 612.0f, 0xFF041008,
				app->web_cast.running ? ui_t("A · Parar Wi-Fi","A · Stop Wi-Fi") : ui_t("A · Ligar Wi-Fi","A · Turn Wi-Fi on"));
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 357.0f, 612.0f, 0xFFFFFFFF, "RT · FTP & Capas");
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 519.0f, 612.0f, 0xFF1A1200, "Y · Capas Online");
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 674.0f, 612.0f, 0xFFFFFFFF, "RB · Layout");
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 817.0f, 612.0f, 0xFFFFFFFF, "X · Atualizar");
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 953.0f, 612.0f, 0xFFE2E8F0, "B · Fechar");
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1090.0f, 612.0f, 0xFFFCA5A5, "START · Sair");
			} else if (app->modal_mode == UI_MODAL_KARAOKE) {
				// Header
				ui_font_draw(ui->font, UI_FONT_TITLE, 90.0f, 78.0f, 0xFFFFFFFF, ui_t("MODO KARAOKÊ · MICROFONE NO CELULAR","KARAOKE MODE · PHONE MICROPHONE"));
				const char *mst = audio->mic_active ? ui_t("• MICROFONE AO VIVO","• MICROPHONE LIVE")
				                : (app->web_cast.running && app->web_cast.has_ip) ? ui_t("• AGUARDANDO MICROFONE","• WAITING FOR MICROPHONE")
				                : "• WI-FI DESLIGADO";
				uint32_t mcol = audio->mic_active ? 0xFF86EFAC
				              : (app->web_cast.running && app->web_cast.has_ip) ? 0xFFFDE68A
				              : 0xFF94A3B8;
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 808.0f, 78.0f, mcol, mst);
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1063.0f, 78.0f,
					app->karaoke_show_guide ? 0xFFFBCFE8 : 0xFFFFFFFF,
					app->karaoke_show_guide ? ui_t("RT · Voltar às Letras","RT · Back to Lyrics") : ui_t("RT · Como Usar (Chrome)","RT · How to Use (Chrome)"));

				// Now Playing & Mic VU Labels
				char np_raw[192], np_fit[128];
				if (audio->title[0] && audio->artist[0])
					snprintf(np_raw, sizeof(np_raw), "%s  —  %s", audio->title, audio->artist);
				else if (audio->title[0])
					snprintf(np_raw, sizeof(np_raw), "%s", audio->title);
				else
					snprintf(np_raw, sizeof(np_raw), ui_t("Nenhuma música tocando (o microfone funciona mesmo pausado!)","No song playing (the mic works even while paused!)"));
				ui_font_fit(UI_FONT_SEMIBOLD, np_raw, np_fit, sizeof(np_fit), 676.0f);
				ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 106.0f, 125.0f, 0xFFF8FAFC, np_fit);

				char kt1[16], kt2[16], ktbuf[40];
				format_time_mmss(audio->position_sec, kt1, sizeof(kt1));
				format_time_mmss(audio->duration_sec, kt2, sizeof(kt2));
				snprintf(ktbuf, sizeof(ktbuf), "%s / %s", kt1, kt2);
				ui_font_draw(ui->font, UI_FONT_SMALL, 704.0f, 147.0f, 0xFFCBD5E1, ktbuf);

				char vu_lbl[48];
				if (audio->mic_active)
					snprintf(vu_lbl, sizeof(vu_lbl), ui_t("MICROFONE AO VIVO · %d%%","MICROPHONE LIVE · %d%%"), (int)(audio->mic_level * 100.0f + 0.5f));
				else
					snprintf(vu_lbl, sizeof(vu_lbl), ui_t("MICROFONE · AGUARDANDO CELULAR","MICROPHONE · WAITING FOR PHONE"));
				ui_font_draw(ui->font, UI_FONT_SMALL, 804.0f, 123.0f,
					audio->mic_active ? 0xFF86EFAC : 0xFF94A3B8, vu_lbl);
	// v1.6.6 heat warning (time-under-load estimate; no temp sensor API in xsdk)
	if (app->heat_level > 0) {
		char heat_buf[96];
		int hm = (int)(app->heat_sec) / 60, hs = (int)(app->heat_sec) % 60;
		if (app->heat_level >= 2)
			snprintf(heat_buf, sizeof(heat_buf), ui_t("Console MUITO quente (%d:%02d) — pause a música e deixe esfriar para não desligar!","Console VERY hot (%d:%02d) — pause the music and let it cool to avoid shutdown!"), hm, hs);
		else
			snprintf(heat_buf, sizeof(heat_buf), ui_t("Console esquentando (%d:%02d) — considere pausar em breve","Console warming up (%d:%02d) — consider pausing soon"), hm, hs);
		ui_font_draw(ui->font, UI_FONT_SMALL, 804.0f, 143.0f, app->heat_level >= 2 ? 0xFFFCA5A5 : 0xFFFDE68A, heat_buf);
	}

				// Center Stage
				if (!app->karaoke_show_guide) {
					const char *src_lbl = app->lyrics.status_text[0]
						? app->lyrics.status_text
						: ui_t("Sem letra carregada","No lyrics loaded");
					char src_fit[96];
					ui_font_fit(UI_FONT_SMALL, src_lbl, src_fit, sizeof(src_fit), 640.0f);
					ui_font_draw(ui->font, UI_FONT_SMALL, 112.0f, 194.0f, 0xFF94A3B8, src_fit);

					if (app->web_cast.running && app->web_cast.has_ip && app->web_cast.url_str[0]) {
						char url_hint[96];
						snprintf(url_hint, sizeof(url_hint), ui_t("Celular: %s  (aba Karaokê)","Phone: %s  (Karaoke tab)"), app->web_cast.url_str);
						ui_font_draw_right(ui->font, UI_FONT_SMALL, 1168.0f, 194.0f, accent_argb, url_hint);
					} else {
						ui_font_draw_right(ui->font, UI_FONT_SMALL, 1168.0f, 194.0f, 0xFFFDE68A,
							ui_t("Aperte LT para abrir o QR Code Wi-Fi","Press LT to open the Wi-Fi QR Code"));
					}

					if (app->lyrics.fetching) {
						ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 336.0f, 0xFFFDE68A,
							ui_t("Buscando letra sincronizada na internet…","Fetching synced lyrics from the internet…"));
						ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 374.0f, 0xFFCBD5E1,
							ui_t("A música e o microfone continuam funcionando normalmente.","Music and microphone keep working normally."));
					} else if (app->lyrics.line_count > 0) {
						int cur = -1;
						if (app->lyrics.synced) {
							cur = lyrics_find_active_line(&app->lyrics, audio->position_sec, audio->duration_sec);
						} else {
							cur = app->karaoke_manual_line;
							if (cur < 0) cur = 0;
							if (cur >= app->lyrics.line_count) cur = app->lyrics.line_count - 1;
						}

						const float row_y[5] = { 244.0f, 290.0f, 354.0f, 418.0f, 464.0f };
						const UiFontStyle row_st[5] = {
							UI_FONT_BODY, UI_FONT_SEMIBOLD, UI_FONT_TITLE, UI_FONT_SEMIBOLD, UI_FONT_BODY
						};
						const uint32_t row_col[5] = {
							0xFF64748B, 0xFF94A3B8, 0xFFFFFFFF, 0xFFCBD5E1, 0xFF64748B
						};

						for (int k = 0; k < 5; k++) {
							int idx = cur + (k - 2);
							if (k == 2 && cur < 0) {
								ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, row_y[2], 0xFFFEF08A,
									ui_t("♪   Preparar para cantar…   ♪","♪   Get ready to sing…   ♪"));
								continue;
							}
							if (idx < 0 || idx >= app->lyrics.line_count)
								continue;
							char lfit[128];
							ui_font_fit(row_st[k], app->lyrics.lines[idx].text, lfit, sizeof(lfit), 996.0f);
							ui_font_draw_center(ui->font, row_st[k], 640.0f, row_y[k], row_col[k], lfit);
						}

						ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 506.0f, 0xFF94A3B8,
							app->lyrics.synced
								? ui_t("Letra salva no USB para uso offline · No celular (aba Karaokê) você pode colar ou enviar outra .lrc","Lyrics saved on USB for offline use · On your phone (Karaoke tab) you can paste or send another .lrc")
								: ui_t("Letra .txt sem tempo · Use o Analógico Direito (Cima/Baixo) para rolar as linhas manualmente","Plain .txt lyrics · Use the Right Stick (Up/Down) to scroll lines manually"));
					} else {
						ui_font_draw_center(ui->font, UI_FONT_TITLE, 640.0f, 250.0f, 0xFFF8FAFC,
							ui_t("Nenhuma letra carregada para esta faixa","No lyrics loaded for this track"));
						ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 294.0f, 0xFFE2E8F0,
							ui_t("• Aperte Y para buscar e baixar a letra sincronizada online (salva no USB).","• Press Y to search and download synced lyrics online (saved on USB)."));
						ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 326.0f, 0xFFE2E8F0,
							ui_t("• Aperte START para digitar o nome da música ou artista no teclado do Xbox.","• Press START to type the song or artist name on the Xbox keyboard."));
						ui_font_draw_center(ui->font, UI_FONT_BODY, 640.0f, 358.0f, 0xFF86EFAC,
							ui_t("• Pelo celular (aba Karaokê): busque no LRCLIB, cole o texto ou envie arquivo .lrc/.txt.","• From your phone (Karaoke tab): search LRCLIB, paste text or send a .lrc/.txt file."));
						ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 394.0f, 0xFF94A3B8,
							ui_t("• Leitura automática no USB: coloque <musica>.lrc/.txt ao lado da música ou na pasta /Letras/.","• Auto-read on USB: put <song>.lrc/.txt next to the song or in /Letras/."));
						ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 484.0f, 0xFFFDE68A,
							ui_t("Primeira vez usando o microfone no Android? Aperte RT para ver o guia rápido do Chrome!","First time using the mic on Android? Press RT for the quick Chrome guide!"));
					}
				} else {
					// Guide View Text (Brazilian Portuguese)
					ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 110.0f, 196.0f, 0xFFFBCFE8,
						ui_t("1. LIBERAR MICROFONE NO CHROME DO ANDROID (SÓ 1 VEZ)","1. ENABLE THE MIC IN ANDROID CHROME (ONE TIME ONLY)"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 226.0f, 0xFFF8FAFC,
						ui_t("Passo 1: Abra o Google Chrome no celular e digite este endereço:","Step 1: Open Google Chrome on your phone and type this address:"));
					ui_font_draw_center(ui->font, UI_FONT_SMALL, 378.0f, 267.0f, 0xFFFBCFE8,
						"chrome://flags/#unsafely-treat-insecure-origin-as-secure");
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 304.0f, 0xFFF8FAFC,
						ui_t("Passo 2: Mude de Disabled para Enabled e escreva na caixa o endereço:","Step 2: Change Disabled to Enabled and enter the address in the box:"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 324.0f, 0xFFCBD5E1,
						ui_t("(use o IP exato do seu Xbox mostrado abaixo — também copiável no celular)","(use the exact IP of your Xbox shown below — also copyable on your phone)"));
					const char *kurl = (app->web_cast.running && app->web_cast.has_ip && app->web_cast.url_str[0])
						? app->web_cast.url_str : "http://<IP-do-Xbox>:8080";
					ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 378.0f, 357.0f, accent_argb, kurl);
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 396.0f, 0xFFF8FAFC,
						ui_t("Passo 3: Toque no botão azul Relaunch (Reiniciar o Chrome).","Step 3: Tap the blue Relaunch button (restart Chrome)."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 422.0f, 0xFFF8FAFC,
						ui_t("Passo 4: Escaneie o QR Code (aperte LT), abra a aba Karaokê no celular,","Step 4: Scan the QR Code (press LT), open the Karaoke tab on your phone,"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 444.0f, 0xFF86EFAC,
						ui_t("toque em Ligar Microfone e aceite a permissão do Android!","tap Turn Microphone On and accept the Android permission!"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 480.0f, 0xFF94A3B8,
						ui_t("Por que precisa disso? O Chrome só libera microfone em sites http://","Why is this needed? Chrome only allows mic on http:// sites"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 110.0f, 500.0f, 0xFF94A3B8,
						ui_t("locais após essa liberação única. Não altera o Bluetooth nem o Rádio 360.","local after this one-time enable. Does not change Bluetooth or Rádio 360."));

					// Right Top: Latency & Feedback
					ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 700.0f, 196.0f, 0xFFFDE68A,
						ui_t("2. DICAS DE ÁUDIO (WI-FI E MICROFONIA)","2. AUDIO TIPS (WI-FI AND FEEDBACK)"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 224.0f, 0xFFF8FAFC,
						ui_t("• Pequeno atraso do Wi-Fi: existe uma latência leve (~80 a 150 ms),","• Small Wi-Fi delay: there is a light latency (~80 to 150 ms),"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 244.0f, 0xFFCBD5E1,
						ui_t("  normal em microfone via rede local. Cante acompanhando a música.","  normal for a local-network mic. Sing along with the music."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 270.0f, 0xFFF8FAFC,
						ui_t("• Evite microfonia (apito): fique a 1,5 m ou mais da caixa de som","• Avoid feedback (squeal): stay 1.5 m or more from the speaker"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 290.0f, 0xFFCBD5E1,
						ui_t("  e não aponte o celular para a TV. Se apitar, abaixe o volume da Voz.","  and never point your phone at the TV. If it squeals, lower the Voice volume."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 316.0f, 0xFF86EFAC,
						ui_t("• O microfone funciona ao vivo mesmo quando a música está pausada.","• The mic works live even when the music is paused."));

					// Right Bottom: Lyrics Tips
					ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 700.0f, 378.0f, 0xFF86EFAC,
						ui_t("3. COMO CARREGAR LETRAS SINCRONIZADAS","3. HOW TO LOAD SYNCED LYRICS"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 406.0f, 0xFFF8FAFC,
						ui_t("• No USB: salve <musica>.lrc ou .txt na mesma pasta ou em /Letras/.","• On USB: save <song>.lrc or .txt in the same folder or in /Letras/."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 430.0f, 0xFFF8FAFC,
						ui_t("• Online no Xbox: aperte Y (busca automática) ou START (digitar nome).","• Online on Xbox: press Y (auto search) or START (type name)."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 454.0f, 0xFFF8FAFC,
						ui_t("• Pelo celular: na aba Karaokê busque no LRCLIB, cole ou envie .lrc/.txt.","• From your phone: in the Karaoke tab search LRCLIB, paste or send .lrc/.txt."));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 480.0f, 0xFFCBD5E1,
						ui_t("• Toda letra baixada ou enviada fica salva no USB para tocar offline!","• Every downloaded or sent lyric stays saved on USB for offline playback!"));
					ui_font_draw(ui->font, UI_FONT_SMALL, 700.0f, 504.0f, 0xFFFDE68A,
						ui_t("Aperte RT novamente para voltar à tela de letras ao vivo.","Press RT again to return to the live lyrics screen."));
				}

				// 4 Mixer Card Texts (y=536..604)
				char mbuf[64];
				ui_font_draw(ui->font, UI_FONT_SMALL, 106.0f, 554.0f, 0xFF94A3B8, ui_t("VOZ (MICROFONE)","VOICE (MICROPHONE)"));
				snprintf(mbuf, sizeof(mbuf), "%d%%", (int)(audio->karaoke_mic_vol * 100.0f + 0.5f));
				ui_font_draw_right(ui->font, UI_FONT_SEMIBOLD, 340.0f, 554.0f, 0xFF86EFAC, mbuf);
				ui_font_draw(ui->font, UI_FONT_SMALL, 106.0f, 571.0f, 0xFFCBD5E1, ui_t("D-Pad Cima / Baixo","D-Pad Up / Down"));

				ui_font_draw(ui->font, UI_FONT_SMALL, 384.0f, 554.0f, 0xFF94A3B8, ui_t("VOLUME DA MÚSICA","MUSIC VOLUME"));
				snprintf(mbuf, sizeof(mbuf), "%d%%", (int)(audio->karaoke_music_vol * 100.0f + 0.5f));
				ui_font_draw_right(ui->font, UI_FONT_SEMIBOLD, 618.0f, 554.0f, accent_argb, mbuf);
				ui_font_draw(ui->font, UI_FONT_SMALL, 384.0f, 571.0f, 0xFFCBD5E1, ui_t("D-Pad Esq / Dir","D-Pad Left / Right"));

				ui_font_draw(ui->font, UI_FONT_SMALL, 662.0f, 554.0f, 0xFF94A3B8, ui_t("REDUZIR VOZ ORIGINAL","REDUCE ORIGINAL VOCAL"));
				ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 662.0f, 577.0f,
					audio->karaoke_vocal_cut > 0 ? 0xFFE9D5FF : 0xFFE2E8F0,
					audio_karaoke_vocal_cut_label(audio->karaoke_vocal_cut));
				ui_font_draw_right(ui->font, UI_FONT_SMALL, 896.0f, 577.0f, 0xFFCBD5E1, ui_t("Botão X","Button X"));

				ui_font_draw(ui->font, UI_FONT_SMALL, 940.0f, 554.0f, 0xFF94A3B8, ui_t("ECO / REVERB NA VOZ","ECHO / REVERB ON VOICE"));
				ui_font_draw(ui->font, UI_FONT_SEMIBOLD, 940.0f, 577.0f,
					audio->karaoke_echo_level > 0 ? 0xFFBAE6FD : 0xFFE2E8F0,
					audio_karaoke_echo_label(audio->karaoke_echo_level));
				ui_font_draw_right(ui->font, UI_FONT_SMALL, 1174.0f, 577.0f, 0xFFCBD5E1, ui_t("Botão LB","Button LB"));

					// Accompaniment status line (v1.6.4) above the mixer cards.
					{
						char acbuf[160];
						// Music sync shift suffix (v1.6.4): shown only when nonzero.
						char shbuf[48] = "";
						if (audio->karaoke_music_shift_ms != 0) {
							snprintf(shbuf, sizeof(shbuf), ui_t(" · música %+d ms"," · music %+d ms"),
								audio->karaoke_music_shift_ms);
						}
						if (!audio->karaoke_accomp) {
							snprintf(acbuf, sizeof(acbuf), ui_t("Acompanhamento: DESLIGADO  ·  LB+RB liga (ou no celular)%s","Accompaniment: OFF  ·  LB+RB turns on (or on your phone)%s"), shbuf);
							ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 526.0f, 0xFF94A3B8, acbuf);
						} else if (audio->karaoke_duck && audio->karaoke_duck_gain < 0.99f) {
							int duck_db = (int)(-20.0f * (float)(log((double)audio->karaoke_duck_gain) / log(10.0)) * 0.4343f + 0.5f);
							if (duck_db < 0) duck_db = 0;
							snprintf(acbuf, sizeof(acbuf),
								ui_t("Acompanhamento LIGADO · música abaixada ao cantar (~-%d dB)%s · LB+RB desliga","Accompaniment ON · music ducks while you sing (~-%d dB)%s · LB+RB turns off"), duck_db, shbuf);
							ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 526.0f, 0xFF86EFAC, acbuf);
						} else {
							snprintf(acbuf, sizeof(acbuf),
								ui_t("Acompanhamento LIGADO · pulso segue sua voz%s · LB+RB desliga","Accompaniment ON · pulse follows your voice%s · LB+RB turns off"), shbuf);
							ui_font_draw_center(ui->font, UI_FONT_SMALL, 640.0f, 526.0f, 0xFFCBD5E1, acbuf);
						}
					}

				// Bottom Action Bar Labels (y=636)
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 161.0f, 636.0f, 0xFF041008,
					audio->state == AUDIO_STATE_PLAYING ? ui_t("A · Pausar","A · Pause") : ui_t("A · Tocar","A · Play"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 320.0f, 636.0f, 0xFF1A1200, ui_t("Y · Buscar Letra","Y · Search Lyrics"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 499.0f, 636.0f, 0xFFFFFFFF, ui_t("START · Digitar Letra","START · Type Lyrics"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 673.0f, 636.0f, 0xFFFFFFFF,
					audio->karaoke_accomp ? ui_t("RB · Próx. Faixa","RB · Next Track") : ui_t("LB+RB · Acompanhar","LB+RB · Accompaniment"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 832.0f, 636.0f, 0xFFFFFFFF,
					app->karaoke_show_guide ? ui_t("RT · Ver Letras","RT · View Lyrics") : ui_t("RT · Guia Chrome","RT · Chrome Guide"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 985.0f, 636.0f, 0xFFFBCFE8, ui_t("LT · QR Code","LT · QR Code"));
				ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 1126.0f, 636.0f, 0xFFE2E8F0, "B · Voltar");
			}

		if (toast_alpha > 0.02f) {
			uint32_t tcol = rgba_to_argb(1.0f, 1.0f, 1.0f, toast_alpha);
			ui_font_draw_center(ui->font, UI_FONT_SEMIBOLD, 640.0f, 106.0f, tcol, app->toast_text);
		}

	ui_font_flush(ui->font, ui->width, ui->height);
	ui_font_end_frame(ui->font);

	xsdk_gpu_resolve(fb_addr, ui->width, ui->height, 0xFF070B14);
	ui->slot_fence[slot] = xsdk_gpu_fence();
	ui->slot_has_fence[slot] = true;
	xsdk_present_end();

	ui->frame_idx++;
	return true;
}
