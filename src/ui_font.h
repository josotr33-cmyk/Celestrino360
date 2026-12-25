#ifndef WAVE360_UI_FONT_H
#define WAVE360_UI_FONT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	UI_FONT_TITLE    = 0, // 23px ExtraBold (Brand, Song Title, Modal Titles)
	UI_FONT_SEMIBOLD = 1, // 17px SemiBold  (Track rows, Artist/Album, IP)
	UI_FONT_BODY     = 2, // 15px Medium    (Tabs, Pills, Breadcrumb, Instructions)
	UI_FONT_SMALL    = 3, // 13px SemiBold  (Badges, Timestamps, Control Bar, Signature)
} UiFontStyle;

typedef struct UiFont UiFont;

UiFont *ui_font_open(void);
void ui_font_close(UiFont *f);

// Call once per frame before any ui_font_draw* calls (waits on ring fence)
void ui_font_begin_frame(UiFont *f);

// Flush all queued glyphs since last flush as a single GPU draw call (respects current scissor)
void ui_font_flush(UiFont *f, uint32_t screen_w, uint32_t screen_h);

// Call once per frame after the last ui_font_flush (records ring fence)
void ui_font_end_frame(UiFont *f);

// Exact proportional pixel width of a UTF-8 string
float ui_font_measure(UiFontStyle style, const char *utf8);

// Truncate UTF-8 string with "…" so its proportional width stays <= max_px
void ui_font_fit(UiFontStyle style, const char *src, char *dst, size_t dst_cap, float max_px);

// Draw text vertically centered around y_mid (optical cap-height center)
void ui_font_draw(UiFont *f, UiFontStyle style, float x, float y_mid, uint32_t argb, const char *utf8);
void ui_font_draw_center(UiFont *f, UiFontStyle style, float cx, float y_mid, uint32_t argb, const char *utf8);
void ui_font_draw_right(UiFont *f, UiFontStyle style, float right_x, float y_mid, uint32_t argb, const char *utf8);

#ifdef __cplusplus
}
#endif

#endif
