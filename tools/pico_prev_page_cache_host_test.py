#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Pico 对称双槽页缓存（下一页预绘 + 上一页快照/空转补绘 + 工具栏避重绘）宿主回归测试。"""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
app_book_path = root / "boards/pico/src/main/apps/app_book.c"
text = app_book_path.read_text()


def extract_function(name):
    m = re.search(r"^(?:static\s+|bool\s+)[^\n]*?\b" + name + r"\s*\([^;{}]*?\)\s*\{", text, re.M)
    assert m, f"Missing function {name}"
    start, at, depth, quote, escape = m.start(), m.end(), 1, None, False
    while depth:
        c = text[at]
        if quote:
            if escape:
                escape = False
            elif c == "\\":
                escape = True
            elif c == quote:
                quote = None
        elif c in "\"'":
            quote = c
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        at += 1
    return text[start:at]


def extract_decl(pattern):
    m = re.search(pattern, text, re.M | re.S)
    assert m, f"Missing declaration matching {pattern}"
    return m.group(0)


# Grab declarations & functions from Pico app_book.c
next_vars = extract_decl(
    r"static uint8_t\* s_next_fb;\nstatic int s_next_page = -1, s_prep_page = -1;\n"
    r"#if defined\(ESP_PLATFORM\) \|\| defined\(KIIKO_TEST_PREV_CACHE\).*?#endif"
)
# Also grab BOOK_PREP_IDLE_US .. reader_prev_prefetch_idle() block
prep_block = extract_decl(
    r"#define BOOK_PREP_RESERVE[^\n]*\n#define BOOK_PREP_IDLE_US[^\n]*\n.*?"
    r"static void reader_prev_prefetch_idle\(app_ctx_t \*ctx\)\s*\{.*?\n\}\n#endif"
)

render_fn = extract_function("render")
present_fn = extract_function("present")
paint_reading_fn = extract_function("paint_reading")
wr_reader_turn_cached_fn = extract_function("wr_reader_turn_cached")
turn_page_fn = extract_function("turn_page")

harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "boards/pico/kiiko_board_config.h"

typedef struct { int x, y, width, height; } EpdRect;
typedef struct { void *hl; uint8_t *fb; int64_t now_ms; unsigned leaf;
                 bool consumed, request_app, request_menu, request_return;
                 struct { bool touched; } *touch; } app_ctx_t;
typedef enum { APP_REDRAW_NONE, APP_REDRAW_DONE, APP_REDRAW_AREA, APP_REDRAW_PAGE, APP_REDRAW_FULL } app_redraw_t;
enum {
    SHELF, MANAGE, READING, TOC, EDIT, SEARCH, IMPORT, COVER_LOOKUP, BULK,
    READER_PANEL_NONE, READER_PANEL_TOUCH_SETTINGS, READER_PANEL_TOUCH_MORE,
    READER_PANEL_FONT_RECOVERY, READER_PANEL_BACKGROUND_PREVIEW, READER_PANEL_SETTINGS
};
enum EpdDrawMode { MODE_GL16, MODE_DU, MODE_GC16 };
enum EpdDrawError { EPD_DRAW_SUCCESS, EPD_DRAW_ERROR };
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define portMAX_DELAY 0
#define UI_LOCK_WIDTH 684
#define UI_LOCK_HEIGHT 1208
#define UI_GRAY_WHITE 0xff
#define EPD_DRAW_ALIGN_CENTER 1
#define BOOK_TOC_ROWS 12
#define E0470_TURN_RTL 1
#define E0470_TURN_LTR -1
#define E0470_TURN_FAST_TICK_US 14000
typedef int EpdWaveform;
static const EpdWaveform E0470_WAVEFORM = 0, E0470_FULL_WAVEFORM = 1, E0470_FOLLOW_WAVEFORM = 2;
static const EpdWaveform *display_reader_soft_turn_waveform(void) { return &E0470_WAVEFORM; }
static const EpdWaveform *display_reader_white_push_waveform(void) { return &E0470_WAVEFORM; }
static const EpdWaveform *display_main_normal_waveform(void) { return &E0470_WAVEFORM; }
static const EpdWaveform *display_main_gray_waveform(void) { return &E0470_WAVEFORM; }
static bool s_rc_full_was_visible, s_shelf_key_paint_pending, s_reader_clock_pending;
static int64_t s_reader_clock_painted_minute;
static size_t s_text_len = 128;
static bool rc_custom_modal(void) { return false; }
static void display_main_transition_cancel(void) {}
static bool reader_indent_present(app_ctx_t *c, app_redraw_t r) { (void)c; (void)r; return false; }
static EpdRect ui_rect_union(EpdRect a, EpdRect b) { (void)b; return a; }
static const char *TAG = "prev-test";
static void test_log(const char *t, const char *f, ...) { (void)t; (void)f; }
#define ESP_LOGI test_log

typedef struct {
    bool started, done;
    uint32_t generation;
    size_t row;
} book_layout_draw_cursor_t;

static void *s_draw_lock, *s_prep_done, *s_prep_task;
static atomic_bool s_prep_stop;
static book_layout_draw_cursor_t s_prep_cursor;
static uint32_t s_next_generation;
''' + next_vars + r'''

static const size_t TEST_FB_BYTES = 256;
static size_t fb_bytes(void) { return TEST_FB_BYTES; }
static size_t s_free_psram = 8u * 1024u * 1024u;
static size_t s_largest_psram = 4u * 1024u * 1024u;
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return s_free_psram; }
static size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return s_largest_psram; }
static void *heap_caps_aligned_alloc(size_t align, size_t sz, unsigned caps) {
    (void)align; (void)caps;
    if (sz > s_free_psram || sz > s_largest_psram) return NULL;
    return calloc(1, sz);
}

static int s_view = READING, s_presented_view = READING, s_reader_panel = READER_PANEL_NONE;
static int s_reader_slider = -1, s_footnote_note = -1, s_pressed_control = -1;
static bool s_toolbar, s_clear_confirm, s_zoom_active, s_reader_fullscreen, s_reader_immersive;
static bool s_book_vertical, s_reading_line, s_reading_line_full;
static int s_reading_line_offset;
static unsigned s_chapter_lead_height, s_chapter_lead_width;
static size_t s_chapter_lead_skip;
static char s_reader_notice[64], s_bg_path[64], s_message[64], s_path[64] = "/sd/book.epub";
static char s_book_title[64] = "TestBook", s_title[64] = "TestBook";
static unsigned s_page, s_chapter, s_page_images_per[8], s_total_pages = 8, s_total_chapters = 2;
static uint32_t s_layout_gen = 1;
static const char *s_text = "text";
static int s_px = 24;
static bool s_txt_opening, s_shelf_page_pending, s_shelf_feedback_pending, s_cover_batch_present_pending;
static bool s_reader_cleanup, s_reader_image_refresh_pending, s_reader_footer_pending, s_reader_turn_pending, s_water_turn_pending;
static bool s_reader_text_frame, s_save_failed, s_input_settle, s_rc_auto_turning, s_part_more, s_part_base;
static bool s_toc_jump_open;
static size_t s_jump_offset;
static unsigned s_toc_jump_percent, s_du_count, s_turns, s_unsaved, s_cover_dirty_mask, s_cover_present_mask;
static int64_t s_du_ms, s_last_turn_ms, s_stats_activity_ms, s_reader_clock_minute, s_notice_until;
static int64_t s_reader_notice_until, s_fake_time_us = 1000000;
static EpdRect s_area, s_du_area;
static enum EpdDrawMode s_mode;
static int s_water_turn_dir;
static struct { bool pending; } s_wr_jump;
static void *s_page_images;
static unsigned s_draw_reader_calls, s_draw_outer_calls, s_slice_steps;
static unsigned s_next_draw_page = 999, s_prev_draw_page = 999;

static uint32_t book_layout_generation(void) { return s_layout_gen; }
static size_t book_layout_page_count(void) { return s_total_pages; }
static size_t book_chapter_count(void) { return s_total_chapters; }
static int book_layout_page_image_count(size_t p) { return p < 8 ? (int)s_page_images_per[p] : 0; }
static const char *app_settings_book_background_path(void) { return s_bg_path; }
static bool app_settings_reader_immersive(void) { return s_reader_immersive; }
static bool app_settings_book_vertical(void) { return s_book_vertical; }
static bool app_settings_book_reading_line(void) { return s_reading_line; }
static bool app_settings_book_reading_line_full(void) { return s_reading_line_full; }
static int app_settings_book_reading_line_offset(void) { return s_reading_line_offset; }
static bool app_settings_reader_hide_images(void) { return false; }
static uint8_t app_settings_reader_full_pages(void) { return 0; }
static int app_settings_reader_turn_effect(void) { return 0; }
static bool reader_chapter_undo_visible(void) { return false; }
static EpdRect body_rect(void) { return (EpdRect){36, 176, 612, 856}; }
static EpdRect reader_area(void) { return (EpdRect){36, 176, 612, 856}; }
static EpdRect progress_rect(void) { return (EpdRect){36, 1040, 612, 42}; }
static EpdRect reader_status_area(void) { return (EpdRect){24, 18, 156, 44}; }
static bool reader_status_visible(void) { return false; }
static void reader_status_paint(uint8_t *fb) { (void)fb; }
static void ui_text_set_system_scale(bool on) { (void)on; }
static void ui_clear_page(uint8_t *fb) { memset(fb, 0xff, fb_bytes()); }
static void ui_nav_status(uint8_t *fb) { (void)fb; }
static void ui_nav_back(uint8_t *fb, int x, int y) { (void)fb; (void)x; (void)y; }
static void ui_text_vc(uint8_t *fb, int x, int y, int px, const char *t, int a, bool b) { (void)fb;(void)x;(void)y;(void)px;(void)t;(void)a;(void)b; }
static void ui_hairline(uint8_t *fb, int y, int x, int w, uint8_t c) { (void)fb;(void)y;(void)x;(void)w;(void)c; }
static void ui_root_background(uint8_t *fb) { (void)fb; }
static int shelf_display_style(void) { return 0; }
static void ui_reader_background_prepare(const char *p) { (void)p; }
static void ui_image_bw_rect(uint8_t *fb, EpdRect r) { (void)fb; (void)r; }
static int64_t esp_timer_get_time(void) { return s_fake_time_us; }
static int64_t ui_nav_clock_minute(void) { return 10; }
static void lock_draw(void) {}
static void unlock_draw(void) {}
#define BOOK_STORE_PATH_MAX 64
#define UI_MARGIN 36
#define UI_GRAY_BLACK 0
#define UI_ICON_CHEVRON_UP 1
#define UI_ICON_CHEVRON_DOWN 2
#define EPD_DRAW_ALIGN_LEFT 0
#define APP_MAIN_REFRESH_NORMAL 0
static int s_category_selected, s_category_menu, s_sort_menu, s_scan_pending, s_visible_count;
static char s_query[16], s_shelf_warning[16];
static const char *shelf_category_name(int c) { (void)c; return "Shelf"; }
static void fit_text(char *s, int p, int w) { (void)s;(void)p;(void)w; }
static void ui_text(uint8_t *fb, int x, int y, int px, const char *t, int a, bool b) { (void)fb;(void)x;(void)y;(void)px;(void)t;(void)a;(void)b; }
static int ui_text_effective_px(int px) { return px; }
static int ui_text_fixed_width_px(int px, const char *t) { (void)px;(void)t; return 20; }
static void ui_draw_icon(uint8_t *fb, int x, int y, int px, int id, int c) { (void)fb;(void)x;(void)y;(void)px;(void)id;(void)c; }
static EpdRect shelf_manage_rect(void) { return (EpdRect){0}; }
static EpdRect shelf_sort_rect(void) { return (EpdRect){0}; }
static void draw_shelf_header_button(uint8_t *fb, EpdRect r, bool b) { (void)fb;(void)r;(void)b; }
static void draw_shelf_page_artwork(app_ctx_t *c, uint8_t *fb) { (void)c;(void)fb; }
static int app_settings_main_refresh_mode(void) { return 0; }
static void display_main_transition_gray_bands(const EpdRect *r, int n) { (void)r;(void)n; }
static unsigned leaves(void) { return 1; }
static void draw_shelf_pager(uint8_t *fb, int v, unsigned l, unsigned tot) { (void)fb;(void)v;(void)l;(void)tot; }
static void ui_nav_draw(uint8_t *fb, int i) { (void)fb;(void)i; }
static void draw_category_menu(uint8_t *fb) { (void)fb; }
static void draw_shelf_sort_menu(uint8_t *fb) { (void)fb; }
static void invalidate_prep(void) { s_next_page = -1; s_prep_page = -1; s_next_generation = 0; memset(&s_prep_cursor, 0, sizeof(s_prep_cursor)); }
static void draw_editor(uint8_t *fb) { (void)fb; }
static void draw_search(uint8_t *fb) { (void)fb; }
static void draw_import(uint8_t *fb) { (void)fb; }
static void draw_cover_lookup(uint8_t *fb) { (void)fb; }
static void draw_bulk(uint8_t *fb, unsigned l) { (void)fb; (void)l; }
static void draw_manage(uint8_t *fb) { (void)fb; }
static void book_toc_render(uint8_t *fb, const char *t, size_t c, size_t p, unsigned l, const char *m) { (void)fb;(void)t;(void)c;(void)p;(void)l;(void)m; }
static void book_toc_render_jump(uint8_t *fb, size_t c, unsigned p) { (void)fb;(void)c;(void)p; }
static size_t book_navigation_count(void) { return 0; }
static size_t book_navigation_chapter(size_t i) { (void)i; return 0; }
static int book_kind(void) { return 0; }
#define BOOK_KIND_TXT 9
static size_t book_navigation_position(size_t c, size_t o) { (void)c; (void)o; return 0; }
static size_t reader_page_offset(size_t p) { (void)p; return 0; }
static void rc_draw_current(uint8_t *fb) { (void)fb; }
static void draw_font_recovery(uint8_t *fb) { (void)fb; }
static void prepare_inline_image(void) {}
static void prepare_covers(app_ctx_t *c) { (void)c; }
static void gather_cover_entry(app_ctx_t *c) { (void)c; }
static bool shelf_cover_frame_ready(void) { return true; }
static void display_main_transition_shelf_page(void) {}
static enum EpdDrawError update_display_area_full_with(void *hl, const EpdWaveform *w, enum EpdDrawMode m, EpdRect r) { (void)hl;(void)w;(void)m;(void)r; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_area_diff_with(void *hl, const EpdWaveform *w, enum EpdDrawMode m, EpdRect r) { (void)hl;(void)w;(void)m;(void)r; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_reader_area(void *hl, const EpdWaveform *w, enum EpdDrawMode m, EpdRect r, bool b) { (void)hl;(void)w;(void)m;(void)r;(void)b; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_water_turn(void *hl, EpdRect r, int d) { (void)hl;(void)r;(void)d; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_text_turn(void *hl, EpdRect r, int d) { (void)hl;(void)r;(void)d; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_full(void *hl) { (void)hl; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_with(void *hl, const EpdWaveform *w, enum EpdDrawMode m) { (void)hl;(void)w;(void)m; return EPD_DRAW_SUCCESS; }
static enum EpdDrawError update_display_fast_page(void *hl) { (void)hl; return EPD_DRAW_SUCCESS; }
static void guard_draw_result(void *hl, enum EpdDrawError e) { (void)hl; (void)e; }
static void present_reader_footer(app_ctx_t *c) { (void)c; }
static void pico_boot_book_end(bool ok) { (void)ok; }
static int e0470_page_turn_tick_us(void) { return 12000; }
static void e0470_page_turn_set_tick_us(int v) { (void)v; }
static bool book_path_is_weread(const char *p) { (void)p; return false; }
static void wr_chapter_cancel(void) {}
static void weread_reader_input(int x) { (void)x; }
static int wr_reader_text_page(void) { return 1; }
static int wr_reader_text_turn(int d) { (void)d; return 1; }
static void rc_pause_auto(void) {}
static void reader_zoom_reset(void) { s_zoom_active = false; }
static void save_progress(void) {}
static bool load_chapter(app_ctx_t *c, size_t ch, size_t off, bool last) { (void)c;(void)ch;(void)off;(void)last; return false; }
static void skip_hidden_image_pages(app_ctx_t *c, int d) { (void)c; (void)d; }
static void set_reader_view(int v) { s_view = v; }
static size_t book_toc_open(size_t p) { (void)p; return 0; }
static void toc_cached_markers_prepare(size_t l) { (void)l; }
static void wr_reader_move(void) {}
static void ticket_count_turn(void) {}
static unsigned percent(size_t p) { return (unsigned)(p * 10u); }
static void copy_text(char *d, size_t c, const char *s) { snprintf(d, c, "%s", s); }
static void ui_fill_rect_fast(EpdRect r, uint8_t c, uint8_t *fb) { (void)r;(void)c;(void)fb; }
static bool app_settings_reader_page_turns(void) { return false; }
#define xSemaphoreCreateMutex() ((void*)1)
#define xSemaphoreCreateBinary() ((void*)1)
static int xTaskCreatePinnedToCore(void (*fn)(void*), const char *n, int s, void *a, int p, void **t, int c) { (void)fn;(void)n;(void)s;(void)a;(void)p;(void)c; *t=(void*)1; return 1; }
#define pdPASS 1
#define ulTaskNotifyTake(a,b) ((void)0)
#define xSemaphoreGive(a) ((void)0)
static void xSemaphoreTake(void *a, int b) { (void)a; (void)b; }
static void xTaskNotifyGive(void *a) { (void)a; }

static uint8_t page_tag(size_t page) { return (uint8_t)(0x20u + page); }
static void draw_reader_outer(uint8_t *fb, size_t page) {
    ++s_draw_outer_calls;
    fb[TEST_FB_BYTES - 1] = (uint8_t)(s_reader_panel != READER_PANEL_NONE ? 0xA0u : page_tag(page));
}
static void draw_reader(uint8_t *fb, size_t page) {
    ++s_draw_reader_calls;
    memset(fb, page_tag(page), TEST_FB_BYTES);
    draw_reader_outer(fb, page);
}
static int book_layout_draw_slice(uint8_t *fb, size_t page, EpdRect body, int px, book_layout_draw_cursor_t *cur) {
    (void)body; (void)px;
    ++s_slice_steps;
    cur->started = true;
    cur->generation = s_layout_gen;
    if (cur->row == 0) memset(fb, 0xff, TEST_FB_BYTES - 1);
    fb[cur->row * 16] = page_tag(page);
    ++cur->row;
    s_fake_time_us += 100;
    if (cur->row >= 3) {
        cur->done = true;
        memset(fb, page_tag(page), TEST_FB_BYTES);
        return 1;
    }
    return 0;
}
static size_t current_toc_position(void) { return 0; }
static bool reader_turn_chrome(app_ctx_t *c) { (void)c; bool ch = s_reader_panel != READER_PANEL_NONE; s_reader_panel = READER_PANEL_NONE; s_reader_slider = -1; return ch; }
static void render(app_ctx_t *ctx, uint8_t *fb);
static app_redraw_t paint_reading(app_ctx_t *ctx, enum EpdDrawMode mode);
''' + prep_block + r'''
''' + render_fn + r'''
''' + paint_reading_fn + r'''
''' + present_fn + r'''
''' + wr_reader_turn_cached_fn + r'''
''' + turn_page_fn + r'''

static void draw_stub_shelf_not_used(void) {}
static void run_tests(void) {
    (void)draw_stub_shelf_not_used;
    uint8_t fb[256];
    memset(fb, 0xff, sizeof(fb));
    app_ctx_t ctx = { .fb = fb, .now_ms = 1000 };

    // 1. Initial render on page 0 + turn forward 0->1->2 snapshots clean pages into s_prev_fb
    s_page = 0;
    render(&ctx, ctx.fb);
    assert(s_draw_reader_calls == 1);
    assert(s_fb_clean_page == 0);
    // Simulate forward prefetch buffer allocated for s_next_fb
    s_next_fb = calloc(1, TEST_FB_BYTES);
    s_next_page = 1;
    s_next_generation = s_layout_gen;
    memset(s_next_fb, page_tag(1), TEST_FB_BYTES);

    // Forward 0 -> 1: page 0 snapshotted into s_prev_fb, page 1 hits s_next_fb
    assert(turn_page(&ctx, 1) == APP_REDRAW_AREA);
    assert(s_page == 1);
    assert(s_draw_reader_calls == 1);
    assert(s_prev_page == 0);

    // Back-turn 1 -> 0: hits s_prev_fb (draw_reader_calls stays 1!) AND promotes page 1 to s_next_fb!
    assert(turn_page(&ctx, -1) == APP_REDRAW_AREA);
    assert(s_page == 0);
    assert(s_draw_reader_calls == 1);
    assert(s_next_page == 1 && s_next_promoted);

    // Forward bounce 0 -> 1: hits promoted s_next_fb with draw_reader_calls still == 1!
    assert(turn_page(&ctx, 1) == APP_REDRAW_AREA);
    assert(s_page == 1);
    assert(s_draw_reader_calls == 1);

    // 2. Consecutive back-turns: advance to page 3 (snapshot page 2), make sure next idle completed, then idle backfills page 1!
    draw_reader(ctx.fb, 2);
    s_page = 2;
    reader_prev_record_clean_fb(2);
    s_next_page = 3;
    s_next_generation = s_layout_gen;
    memset(s_next_fb, page_tag(3), TEST_FB_BYTES);
    assert(turn_page(&ctx, 1) == APP_REDRAW_AREA);
    assert(s_page == 3 && s_prev_page == 2);
    // Back 3 -> 2 hits s_prev_fb
    assert(turn_page(&ctx, -1) == APP_REDRAW_AREA);
    assert(s_page == 2);
    unsigned draws_before = s_draw_reader_calls;
    // Now idle on page 2 (next=3 is ready): reader_prev_prefetch_idle prefetches page 1 in slices!
    reader_prev_prefetch_idle(&ctx);
    assert(s_prev_page == 1);
    // Back 2 -> 1 hits idle-prefetched s_prev_fb with 0 draw_reader calls!
    assert(turn_page(&ctx, -1) == APP_REDRAW_AREA);
    assert(s_page == 1);
    assert(s_draw_reader_calls == draws_before);

    // 3. Toolbar open / close on same page: pre-chrome snapshot preserves body in s_prev_fb so closing toolbar hits cache!
    reader_prev_invalidate();
    s_next_page = -1;
    s_page = 4;
    draw_reader(ctx.fb, 4);
    reader_prev_record_clean_fb(4);
    unsigned before_toolbar = s_draw_reader_calls;
    // User taps toolbar open (panel changes from NONE -> SETTINGS) -> present(APP_REDRAW_PAGE)
    s_reader_panel = READER_PANEL_SETTINGS;
    present(&ctx, APP_REDRAW_PAGE);
    // present() snapshotted clean page 4 BEFORE render(), and render() took it from s_prev_fb! Zero draw_reader() calls!
    assert(s_draw_reader_calls == before_toolbar);
    assert(s_prev_page == 4);
    assert(ctx.fb[TEST_FB_BYTES - 1] == 0xA0u);
    // Closing toolbar -> READER_PANEL_NONE also hits s_prev_fb with 0 draw_reader() calls!
    s_reader_panel = READER_PANEL_NONE;
    present(&ctx, APP_REDRAW_PAGE);
    assert(s_draw_reader_calls == before_toolbar);
    assert(ctx.fb[TEST_FB_BYTES - 1] == page_tag(4));

    // 4. Style / layout / image / wallpaper invalidation checks
    // 4a. Fullscreen toggle changes style_hash -> promoted s_next_fb AND s_prev_fb rejected
    s_page = 2;
    draw_reader(ctx.fb, 2);
    reader_prev_record_clean_fb(2);
    assert(turn_page(&ctx, 1) == APP_REDRAW_AREA);
    assert(s_prev_page == 2);
    assert(turn_page(&ctx, -1) == APP_REDRAW_AREA);
    assert(s_next_promoted);
    s_reader_fullscreen = true;
    // Turning forward now must reject s_next_promoted due to style_hash change
    unsigned before_fs = s_draw_reader_calls;
    assert(turn_page(&ctx, 1) == APP_REDRAW_AREA);
    assert(s_draw_reader_calls == before_fs + 1);
    s_reader_fullscreen = false;

    // 4b. Image/background disqualification
    s_page_images_per[3] = 1;
    assert(!reader_prev_can_cache_page(3));
    s_page_images_per[3] = 0;
    strcpy(s_bg_path, "/sd/bg.png");
    assert(!reader_prev_can_cache_page(3));
    s_bg_path[0] = 0;

    // 5. PSRAM free (2048 KiB reserve) and largest-block (1024 KiB reserve) enforcement
    reader_prev_release();
    s_free_psram = KIIKO_BOARD_CACHE_PSRAM_RESERVE_KB * 1024u + TEST_FB_BYTES - 1u;
    s_largest_psram = 4u * 1024u * 1024u;
    assert(!reader_prev_buffer());
    s_free_psram = 8u * 1024u * 1024u;
    s_largest_psram = KIIKO_BOARD_CACHE_BLOCK_RESERVE_KB * 1024u + TEST_FB_BYTES - 1u;
    assert(!reader_prev_buffer());
    s_largest_psram = KIIKO_BOARD_CACHE_BLOCK_RESERVE_KB * 1024u + TEST_FB_BYTES;
    assert(reader_prev_buffer());
    reader_prev_release();
    free(s_next_fb);
    s_next_fb = NULL;
    puts("PASS: Pico symmetric 2-slot prev-page cache, toolbar reuse & PSRAM reserve guards passed!");
}

int main(void) {
    run_tests();
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="pico-prev-cache-") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(harness)
    subprocess.run([
        "/usr/bin/cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-function", "-Wno-unused-variable",
        "-DKIIKO_TEST_PREV_CACHE",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        f"-I{root}", str(src), "-o", str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
