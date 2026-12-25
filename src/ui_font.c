#include "ui_font.h"

#include "../build/ui_font_atlas.h"
#include "../build/wave360_shaders.h"

#include "xsdk/gpu.h"
#include "xsdk/shader.h"
#include "xsdk/texture.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
	// Per vertex: pos(2) + color(4) + uv(2) = 8 floats = 32 bytes
	FONT_VERT_FLOATS = 8,
	FONT_STRIDE_BYTES = FONT_VERT_FLOATS * 4,
	// Up to 3072 glyphs per frame = 18432 verts = 589 KB per ring slot
	FONT_MAX_GLYPHS = 3072,
	FONT_MAX_VERTS = FONT_MAX_GLYPHS * 6,
	FONT_SLOT_BYTES = FONT_MAX_VERTS * FONT_STRIDE_BYTES,
	FONT_RING_SLOTS = 2,
};

struct UiFont {
	XsdkTexture atlas;
	XsdkSamplerState sampler;
	XsdkShader vs;
	XsdkShader ps;
	XsdkBlendState blend_alpha;
	XsdkDepthStencilState depth_off;
	XsdkRasterState raster_none;

	volatile uint32_t *gpu_mem;
	uint32_t gpu_addr;
	volatile uint32_t *slot_ptr[FONT_RING_SLOTS];
	uint32_t slot_addr[FONT_RING_SLOTS];
	uint32_t slot_fence[FONT_RING_SLOTS];
	bool slot_has_fence[FONT_RING_SLOTS];
	uint32_t frame_idx;

	float *cpu_verts;
	uint32_t vert_count;
	uint32_t flushed_verts;

	int16_t ascii_map[128];
	int16_t fallback_idx;
};

static bool rle_decode_atlas(uint8_t *dst, size_t dst_bytes)
{
	size_t out = 0;
	size_t i = 0;
	while (i < UI_FONT_RLE_BYTES && out < dst_bytes) {
		uint8_t ctrl = ui_font_atlas_rle[i++];
		if (ctrl < 128) {
			size_t run = (size_t)ctrl + 1;
			if (i >= UI_FONT_RLE_BYTES || out + run > dst_bytes)
				return false;
			uint8_t val = ui_font_atlas_rle[i++];
			memset(dst + out, val, run);
			out += run;
		} else {
			size_t lit = (size_t)(ctrl - 127);
			if (i + lit > UI_FONT_RLE_BYTES || out + lit > dst_bytes)
				return false;
			memcpy(dst + out, ui_font_atlas_rle + i, lit);
			i += lit;
			out += lit;
		}
	}
	return out == dst_bytes;
}

static uint32_t next_utf8_cp(const uint8_t **pp)
{
	const uint8_t *p = *pp;
	if (!p || !*p)
		return 0;
	if (*p < 0x80) {
		*pp = p + 1;
		return *p;
	}
	if ((*p & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
		uint32_t cp = ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
		*pp = p + 2;
		return cp;
	}
	if ((*p & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
		uint32_t cp = ((uint32_t)(p[0] & 0x0F) << 12) |
		              ((uint32_t)(p[1] & 0x3F) << 6) |
		              (uint32_t)(p[2] & 0x3F);
		*pp = p + 3;
		return cp;
	}
	if ((*p & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		uint32_t cp = ((uint32_t)(p[0] & 0x07) << 18) |
		              ((uint32_t)(p[1] & 0x3F) << 12) |
		              ((uint32_t)(p[2] & 0x3F) << 6) |
		              (uint32_t)(p[3] & 0x3F);
		*pp = p + 4;
		return cp;
	}
	*pp = p + 1;
	return '?';
}

static int find_glyph_index(uint32_t cp)
{
	int lo = 0;
	int hi = UI_FONT_GLYPH_COUNT - 1;
	while (lo <= hi) {
		int mid = (lo + hi) >> 1;
		uint32_t v = ui_font_codepoints[mid];
		if (v == cp)
			return mid;
		if (v < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

static inline int lookup_glyph(const UiFont *f, uint32_t cp)
{
	if (cp < 128)
		return f ? f->ascii_map[cp] : find_glyph_index(cp);
	int idx = find_glyph_index(cp);
	if (idx >= 0)
		return idx;
	return f ? f->fallback_idx : find_glyph_index('?');
}

UiFont *ui_font_open(void)
{
	UiFont *f = (UiFont *)calloc(1, sizeof(UiFont));
	if (!f)
		return NULL;

	f->fallback_idx = (int16_t)find_glyph_index('?');
	if (f->fallback_idx < 0)
		f->fallback_idx = 0;
	for (uint32_t c = 0; c < 128; c++) {
		int idx = find_glyph_index(c);
		f->ascii_map[c] = (int16_t)(idx >= 0 ? idx : f->fallback_idx);
	}

	// Decode RLE atlas and upload as tiled R8 GPU texture
	const size_t atlas_bytes = (size_t)UI_FONT_ATLAS_W * UI_FONT_ATLAS_H;
	uint8_t *texels = (uint8_t *)malloc(atlas_bytes);
	if (!texels || !rle_decode_atlas(texels, atlas_bytes)) {
		free(texels);
		free(f);
		return NULL;
	}

	if (!NT_SUCCESS(xsdk_texture_create(&f->atlas, XSDK_FORMAT_R8, UI_FONT_ATLAS_W, UI_FONT_ATLAS_H, 1, true))) {
		free(texels);
		free(f);
		return NULL;
	}
	xsdk_texture_upload(&f->atlas, 0, texels, UI_FONT_ATLAS_W);
	xsdk_gpu_invalidate(f->atlas.address, f->atlas.size_bytes);
	free(texels);

	const XsdkSampler samp = {
		.mag_filter = XSDK_FILTER_LINEAR,
		.min_filter = XSDK_FILTER_LINEAR,
		.mip_filter = XSDK_FILTER_POINT,
		.address_u = XSDK_ADDRESS_CLAMP,
		.address_v = XSDK_ADDRESS_CLAMP,
		.address_w = XSDK_ADDRESS_CLAMP,
	};
	xsdk_texture_sampler_state(&f->sampler, &samp);

	bool ok = true;
	ok = ok && NT_SUCCESS(xsdk_shader_load(&f->vs, font_vert.container, font_vert.container_bytes));
	ok = ok && NT_SUCCESS(xsdk_shader_load(&f->ps, font_frag.container, font_frag.container_bytes));

	const XsdkVertexElement layout[] = {
		{ .usage = XSDK_USAGE_POSITION, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 0 },
		{ .usage = XSDK_USAGE_COLOR,    .usage_index = 0, .format = XSDK_VERTEX_FLOAT4, .stream = 0, .offset_bytes = 8 },
		{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .stream = 0, .offset_bytes = 24 },
	};
	const uint32_t stride = FONT_STRIDE_BYTES;
	ok = ok && NT_SUCCESS(xsdk_shader_set_vertex_layout(&f->vs, layout, 3, &stride));

	f->gpu_mem = xsdk_gpu_alloc(FONT_RING_SLOTS * FONT_SLOT_BYTES);
	f->cpu_verts = (float *)malloc(FONT_SLOT_BYTES);
	if (!ok || !f->gpu_mem || !f->cpu_verts) {
		ui_font_close(f);
		return NULL;
	}

	f->gpu_addr = xsdk_gpu_address(f->gpu_mem);
	for (uint32_t s = 0; s < FONT_RING_SLOTS; s++) {
		uint32_t off = s * FONT_SLOT_BYTES;
		f->slot_ptr[s] = f->gpu_mem + off / 4;
		f->slot_addr[s] = f->gpu_addr + off;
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
	xsdk_gpu_blend_state(&f->blend_alpha, &alpha_b);
	xsdk_gpu_depth_stencil_state(&f->depth_off, &(const XsdkDepthStencil){ .depth_test = false });
	xsdk_gpu_raster_state(&f->raster_none, &(const XsdkRaster){ .cull = XSDK_CULL_NONE });
	return f;
}

void ui_font_close(UiFont *f)
{
	if (!f)
		return;
	xsdk_gpu_wait(xsdk_gpu_fence(), 2000);
	if (f->gpu_mem)
		xsdk_gpu_free(f->gpu_mem);
	xsdk_shader_free(&f->ps);
	xsdk_shader_free(&f->vs);
	xsdk_texture_free(&f->atlas);
	free(f->cpu_verts);
	free(f);
}

void ui_font_begin_frame(UiFont *f)
{
	if (!f)
		return;
	uint32_t slot = f->frame_idx & 1u;
	if (f->slot_has_fence[slot]) {
		xsdk_gpu_wait(f->slot_fence[slot], 1000);
	}
	f->vert_count = 0;
	f->flushed_verts = 0;
}

void ui_font_flush(UiFont *f, uint32_t screen_w, uint32_t screen_h)
{
	if (!f || f->vert_count <= f->flushed_verts)
		return;

	uint32_t slot = f->frame_idx & 1u;
	uint32_t start_v = f->flushed_verts;
	uint32_t draw_v = f->vert_count - start_v;

	uint32_t start_dwords = start_v * FONT_VERT_FLOATS;
	uint32_t count_dwords = draw_v * FONT_VERT_FLOATS;
	volatile uint32_t *dst = f->slot_ptr[slot] + start_dwords;
	const uint32_t *src = (const uint32_t *)(f->cpu_verts + start_dwords);
	for (uint32_t i = 0; i < count_dwords; i++)
		dst[i] = src[i];
	__asm__ volatile("sync" ::: "memory");

	uint32_t byte_off = start_v * FONT_STRIDE_BYTES;
	uint32_t byte_len = draw_v * FONT_STRIDE_BYTES;
	xsdk_gpu_invalidate(f->slot_addr[slot] + byte_off, byte_len);

	const float to_clip[4] = {
		2.0f / (float)screen_w,
		-2.0f / (float)screen_h,
		-1.0f,
		1.0f,
	};

	xsdk_gpu_set_blend(&f->blend_alpha);
	xsdk_gpu_set_depth_stencil(&f->depth_off);
	xsdk_gpu_set_raster(&f->raster_none);
	xsdk_gpu_set_shaders(&f->vs, &f->ps);
	xsdk_built_shader_set_literals(&font_frag);
	xsdk_gpu_set_vertex_constants(0, to_clip, 1);
	xsdk_gpu_set_texture(0, &f->atlas, &f->sampler);
	xsdk_gpu_set_vertices(0, f->slot_addr[slot] + byte_off, byte_len);
	xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, draw_v);

	f->flushed_verts = f->vert_count;
}

void ui_font_end_frame(UiFont *f)
{
	if (!f)
		return;
	uint32_t slot = f->frame_idx & 1u;
	f->slot_fence[slot] = xsdk_gpu_fence();
	f->slot_has_fence[slot] = true;
	f->frame_idx++;
}

float ui_font_measure(UiFontStyle style, const char *utf8)
{
	if (!utf8 || !utf8[0])
		return 0.0f;
	int s = (int)style;
	if (s < 0 || s >= UI_FONT_STYLE_COUNT)
		s = UI_FONT_BODY;
	float w = 0.0f;
	const uint8_t *p = (const uint8_t *)utf8;
	while (*p) {
		uint32_t cp = next_utf8_cp(&p);
		int gi = find_glyph_index(cp);
		if (gi < 0)
			gi = find_glyph_index('?');
		if (gi >= 0)
			w += (float)ui_font_glyphs[s][gi].advance;
	}
	return w;
}

void ui_font_fit(UiFontStyle style, const char *src, char *dst, size_t dst_cap, float max_px)
{
	if (!dst || dst_cap == 0)
		return;
	if (!src || !src[0]) {
		dst[0] = '\0';
		return;
	}
	if (ui_font_measure(style, src) <= max_px) {
		size_t n = strlen(src);
		if (n >= dst_cap)
			n = dst_cap - 1;
		memcpy(dst, src, n);
		dst[n] = '\0';
		return;
	}

	int s = (int)style;
	if (s < 0 || s >= UI_FONT_STYLE_COUNT)
		s = UI_FONT_BODY;
	int ell_gi = find_glyph_index(0x2026); // '…'
	float ell_w = (ell_gi >= 0) ? (float)ui_font_glyphs[s][ell_gi].advance : 12.0f;
	float budget = max_px - ell_w;
	if (budget < 0.0f)
		budget = 0.0f;

	float acc = 0.0f;
	const uint8_t *p = (const uint8_t *)src;
	const uint8_t *last_ok = p;
	while (*p) {
		const uint8_t *before = p;
		uint32_t cp = next_utf8_cp(&p);
		int gi = find_glyph_index(cp);
		if (gi < 0)
			gi = find_glyph_index('?');
		float adv = (gi >= 0) ? (float)ui_font_glyphs[s][gi].advance : 0.0f;
		if (acc + adv > budget)
			break;
		if ((size_t)(p - (const uint8_t *)src) + 4 >= dst_cap)
			break;
		acc += adv;
		last_ok = p;
		(void)before;
	}

	size_t keep = (size_t)(last_ok - (const uint8_t *)src);
	// Trim trailing spaces before ellipsis
	while (keep > 0 && src[keep - 1] == ' ')
		keep--;
	if (keep + 4 >= dst_cap)
		keep = (dst_cap > 4) ? (dst_cap - 4) : 0;
	memcpy(dst, src, keep);
	// UTF-8 for '…' (U+2026) = E2 80 A6
	if (keep + 3 < dst_cap) {
		dst[keep++] = (char)0xE2;
		dst[keep++] = (char)0x80;
		dst[keep++] = (char)0xA6;
	}
	dst[keep] = '\0';
}

static inline void emit_vert(float *v, float x, float y, float r, float g, float b, float a, float u, float tv)
{
	v[0] = x;
	v[1] = y;
	v[2] = r;
	v[3] = g;
	v[4] = b;
	v[5] = a;
	v[6] = u;
	v[7] = tv;
}

void ui_font_draw(UiFont *f, UiFontStyle style, float x, float y_mid, uint32_t argb, const char *utf8)
{
	if (!f || !utf8 || !utf8[0])
		return;
	int s = (int)style;
	if (s < 0 || s >= UI_FONT_STYLE_COUNT)
		s = UI_FONT_BODY;

	const UiFontStyleMetrics *m = &ui_font_styles[s];
	// Align optical center of capital letters to y_mid:
	// baseline = y_mid + cap_height * 0.5, top_of_line = baseline - ascent
	float y_top = floorf(y_mid + (float)m->cap_height * 0.5f - (float)m->ascent + 0.5f);
	float pen_x = floorf(x + 0.5f);

	const float a = (float)((argb >> 24) & 0xFFu) / 255.0f;
	const float r = (float)((argb >> 16) & 0xFFu) / 255.0f;
	const float g = (float)((argb >> 8) & 0xFFu) / 255.0f;
	const float b = (float)(argb & 0xFFu) / 255.0f;
	const float inv_w = 1.0f / (float)UI_FONT_ATLAS_W;
	const float inv_h = 1.0f / (float)UI_FONT_ATLAS_H;

	const uint8_t *p = (const uint8_t *)utf8;
	while (*p) {
		uint32_t cp = next_utf8_cp(&p);
		int gi = lookup_glyph(f, cp);
		if (gi < 0)
			continue;
		const UiFontGlyph *gl = &ui_font_glyphs[s][gi];
		if (gl->w > 0 && gl->h > 0) {
			if (f->vert_count + 6 > FONT_MAX_VERTS)
				break;
			float x0 = pen_x + (float)gl->xoff;
			float y0 = y_top + (float)gl->yoff;
			float x1 = x0 + (float)gl->w;
			float y1 = y0 + (float)gl->h;

			float u0 = (float)gl->x * inv_w;
			float v0 = (float)gl->y * inv_h;
			float u1 = (float)(gl->x + gl->w) * inv_w;
			float v1 = (float)(gl->y + gl->h) * inv_h;

			float *v = f->cpu_verts + (size_t)f->vert_count * FONT_VERT_FLOATS;
			emit_vert(v + 0 * FONT_VERT_FLOATS, x0, y0, r, g, b, a, u0, v0);
			emit_vert(v + 1 * FONT_VERT_FLOATS, x1, y0, r, g, b, a, u1, v0);
			emit_vert(v + 2 * FONT_VERT_FLOATS, x0, y1, r, g, b, a, u0, v1);
			emit_vert(v + 3 * FONT_VERT_FLOATS, x1, y0, r, g, b, a, u1, v0);
			emit_vert(v + 4 * FONT_VERT_FLOATS, x1, y1, r, g, b, a, u1, v1);
			emit_vert(v + 5 * FONT_VERT_FLOATS, x0, y1, r, g, b, a, u0, v1);
			f->vert_count += 6;
		}
		pen_x += (float)gl->advance;
	}
}

void ui_font_draw_center(UiFont *f, UiFontStyle style, float cx, float y_mid, uint32_t argb, const char *utf8)
{
	float w = ui_font_measure(style, utf8);
	ui_font_draw(f, style, cx - w * 0.5f, y_mid, argb, utf8);
}

void ui_font_draw_right(UiFont *f, UiFontStyle style, float right_x, float y_mid, uint32_t argb, const char *utf8)
{
	float w = ui_font_measure(style, utf8);
	ui_font_draw(f, style, right_x - w, y_mid, argb, utf8);
}
