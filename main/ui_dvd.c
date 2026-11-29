/*
 * DVD screens (large layout, with the DVD video experiment): the disc's title list when a DVD is in the drive, and
 * during playback a transport bar shown over the video by tapping the screen.
 *
 * During playback the video owns the panel's frame buffers: LVGL keeps running (touch), but on a screen of its own
 * whose bar rows are copied into an overlay buffer by a replacement flush callback; the video blends that buffer
 * over its pictures while the bar is shown.
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "src/display/lv_display_private.h" /* flush_cb */
#include "app.h"
#include "board.h"
#include "ui_priv.h"
#include "video.h"
#include "dvd_menu.h"
#include "ui_dvd.h"

#define SCR_W     BOARD_LCD_H_RES
#define SCR_H     BOARD_LCD_V_RES
#define BAR_H     160
#define BAR_Y     (SCR_H - BAR_H)
#define HIDE_MS   4000
#define SEEK_STEP_MS 30000

static struct {
    /* title list (main screen) */
    lv_obj_t *panel, *label, *info, *list, *play, *msg;
    int main_title;
    const dvd_disc_t *disc_shown;
    char label_shown[64];
    uint32_t info_shown;
    /* playback */
    lv_obj_t *main_scr, *video_scr, *bar, *bar_info, *pos, *dur, *seek, *btn_play, *btn_menu, *vol;
    lv_obj_t *catcher; /* over the bar while it's hidden: its controls take no touches then */
    bool vol_dragging;
    uint16_t *ov;
    lv_display_flush_cb_t panel_flush;
    bool in_video;
    bool bar_shown;
    bool dragging;
    bool was_menu;
    int64_t hide_at;
} U;

static void fmt_ms(char *buf, size_t len, uint32_t ms)
{
    uint32_t s = ms / 1000;
    if (s >= 3600) {
        snprintf(buf, len, "%"PRIu32":%02"PRIu32":%02"PRIu32, s / 3600, s / 60 % 60, s % 60);
    } else {
        snprintf(buf, len, "%"PRIu32":%02"PRIu32, s / 60, s % 60);
    }
}

/* ------------------------------------------------------------------------ */
/* Transport bar                                                            */
/* ------------------------------------------------------------------------ */

static void bar_show(bool on)
{
    U.bar_shown = on;
    U.hide_at = esp_timer_get_time() / 1000 + HIDE_MS;
    video_overlay_show(on);
    if (on) {
        lv_obj_add_flag(U.catcher, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(U.catcher, LV_OBJ_FLAG_HIDDEN);
    }
}

static void bar_touched(void)
{
    U.hide_at = esp_timer_get_time() / 1000 + HIDE_MS;
}

/** Bar rows -> overlay buffer (instead of the panel) */
static void overlay_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    int w = lv_area_get_width(area);
    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    for (int y = area->y1; y <= area->y2; y++) {
        if (y >= BAR_Y && y < SCR_H && area->x1 >= 0 && area->x2 < SCR_W) {
            memcpy(U.ov + (y - BAR_Y) * SCR_W + area->x1, px + (y - area->y1) * stride, w * 2);
        }
    }
    video_overlay_changed();
    lv_display_flush_ready(disp);
}

/** A tap on a menu button activates it: true if there was one */
static bool menu_tap(void)
{
    lv_indev_t *in = lv_indev_active();
    video_state_t st;
    video_get_state(&st);
    if (!in || !st.menu || !st.buttons) {
        return false; /* titles may have buttons too, but their subpicture isn't shown */
    }
    lv_point_t p;
    lv_indev_get_point(in, &p);
    int b = dvd_menu_hit(p.x, p.y);
    if (b) {
        video_cmd(VCMD_BUTTON, b, 0);
    }
    return b != 0;
}

static bool in_menu(void)
{
    video_state_t st;
    video_get_state(&st);
    return st.menu;
}

/* Short taps: menu buttons; outside them in a title, show / hide the bar. In a menu a tap elsewhere doesn't bring
 * the bar up (it would cover the menu), a long press does. (Short clicks: not sent after a long press.) */
static void screen_click_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == U.video_scr && !menu_tap() && (U.bar_shown || !in_menu())) {
        bar_show(!U.bar_shown);
    }
}

/* A tap on the hidden bar only shows it (or activates a menu button there) */
static void catcher_cb(lv_event_t *e)
{
    if (!menu_tap() && !in_menu()) {
        bar_show(true);
    }
}

static void long_press_cb(lv_event_t *e)
{
    bar_show(true);
}

static void btn_cb(lv_event_t *e)
{
    if (!ui_released_inside(e)) {
        return;
    }
    bar_touched();
    video_state_t st;
    video_get_state(&st);
    switch ((intptr_t)lv_event_get_user_data(e)) {
    case 0: /* previous chapter: restart this one if more than 3 s in */
        if (st.pos_ms > video_chapter_start(st.chapter) + 3000 || st.chapter <= 1) {
            video_cmd(VCMD_PLAY_CHAPTER, st.title, st.chapter);
        } else {
            video_cmd(VCMD_PLAY_CHAPTER, st.title, st.chapter - 1);
        }
        break;
    case 1:
        video_cmd(VCMD_SEEK, 0, st.pos_ms > SEEK_STEP_MS ? st.pos_ms - SEEK_STEP_MS : 0);
        break;
    case 2:
        video_cmd(VCMD_PAUSE, 0, 0);
        break;
    case 3:
        if (st.pos_ms + SEEK_STEP_MS < st.duration_ms) {
            video_cmd(VCMD_SEEK, 0, st.pos_ms + SEEK_STEP_MS);
        }
        break;
    case 4:
        if (st.chapter < st.chapters) {
            video_cmd(VCMD_PLAY_CHAPTER, st.title, st.chapter + 1);
        }
        break;
    case 5:
        video_cmd(VCMD_STOP, 0, 0);
        break;
    case 6: /* in a title: the disc's menu; in a menu: back to the title */
        if (st.menu) {
            if (st.can_resume) {
                video_cmd(VCMD_RESUME, 0, 0);
            }
        } else {
            video_cmd(VCMD_MENU, DVD_MENU_ROOT, 0);
        }
        break;
    }
}

/** Input events of a slider (not drawing etc., which LV_EVENT_ALL also delivers) */
static bool is_input(lv_event_code_t code)
{
    return code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED ||
           code == LV_EVENT_PRESS_LOST || code == LV_EVENT_VALUE_CHANGED;
}

static void seek_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (!is_input(code)) {
        return;
    }
    bar_touched();
    if (code == LV_EVENT_PRESSED) {
        U.dragging = true;
    } else if (code == LV_EVENT_VALUE_CHANGED && U.dragging) {
        char buf[16];
        fmt_ms(buf, sizeof(buf), (uint32_t)lv_slider_get_value(U.seek) * 1000);
        lv_label_set_text(U.pos, buf);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        U.dragging = false;
        video_cmd(VCMD_SEEK, 0, (uint32_t)lv_slider_get_value(U.seek) * 1000);
    }
}

static lv_obj_t *bar_button(int x, int w, const char *sym, int id)
{
    lv_obj_t *b = lv_button_create(U.bar);
    lv_obj_set_pos(b, x, 72);
    lv_obj_set_size(b, w, 78);
    lv_obj_add_flag(b, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x30363d), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &font_text_28, 0);
    lv_label_set_text(l, sym);
    lv_obj_center(l);
    return b;
}

static void vol_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (!is_input(code)) {
        return;
    }
    bar_touched();
    if (code == LV_EVENT_PRESSED) {
        U.vol_dragging = true;
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        player_command(PLAYER_CMD_VOLUME_SET, lv_slider_get_value(U.vol)); /* raw 0 .. PLAYER_VOLUME_MAX */
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        U.vol_dragging = false;
    }
}

static void build_video_screen(void)
{
    U.ov = heap_caps_calloc(1, SCR_W * BAR_H * 2, MALLOC_CAP_SPIRAM);
    video_overlay_setup(U.ov, BAR_Y, BAR_H);

    U.video_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(U.video_scr, lv_color_black(), 0);
    lv_obj_remove_flag(U.video_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(U.video_scr, screen_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(U.video_scr, long_press_cb, LV_EVENT_LONG_PRESSED, NULL);

    U.bar = lv_obj_create(U.video_scr);
    lv_obj_set_pos(U.bar, 0, BAR_Y);
    lv_obj_set_size(U.bar, SCR_W, BAR_H);
    lv_obj_set_style_bg_color(U.bar, lv_color_hex(0x0d1117), 0);
    lv_obj_set_style_radius(U.bar, 0, 0);
    lv_obj_set_style_border_width(U.bar, 0, 0);
    lv_obj_set_style_pad_all(U.bar, 0, 0);
    lv_obj_remove_flag(U.bar, LV_OBJ_FLAG_SCROLLABLE);

    U.bar_info = ui_make_label(U.bar, &font_text_20, lv_color_white(), 24, 10, 560);
    U.pos = ui_make_label(U.bar, &font_text_20, lv_color_white(), 24, 38, 110);
    U.dur = ui_make_label(U.bar, &font_text_20, UI_COLOR_DIM, SCR_W - 24 - 110, 38, 110);
    lv_obj_set_style_text_align(U.dur, LV_TEXT_ALIGN_RIGHT, 0);

    U.seek = lv_slider_create(U.bar);
    lv_obj_set_pos(U.seek, 150, 46);
    lv_obj_set_size(U.seek, SCR_W - 300, 10);
    lv_obj_set_style_bg_color(U.seek, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(U.seek, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_ext_click_area(U.seek, 20);
    lv_obj_add_event_cb(U.seek, seek_cb, LV_EVENT_ALL, NULL);

    static const char *const syms[7] = {LV_SYMBOL_PREV, LV_SYMBOL_LEFT, LV_SYMBOL_PAUSE, LV_SYMBOL_RIGHT,
                                        LV_SYMBOL_NEXT, LV_SYMBOL_STOP, LV_SYMBOL_HOME};
    const int w = 84, gap = 12, x0 = 24; /* volume on the right */
    for (int i = 0; i < 7; i++) {
        lv_obj_t *b = bar_button(x0 + i * (w + gap), w, syms[i], i);
        if (i == 2) {
            U.btn_play = lv_obj_get_child(b, 0);
        } else if (i == 6) {
            U.btn_menu = lv_obj_get_child(b, 0);
        }
    }

    /* volume: the player's (also the CD and web UI volume) */
    const int vx = x0 + 7 * w + 6 * gap + 40;
    lv_obj_t *icon = ui_make_label(U.bar, &font_text_28, lv_color_white(), vx, 96, 0);
    lv_label_set_text(icon, LV_SYMBOL_VOLUME_MAX);
    U.vol = lv_slider_create(U.bar);
    lv_obj_set_pos(U.vol, vx + 48, 106);
    lv_obj_set_size(U.vol, SCR_W - 24 - (vx + 48) - 12, 12);
    lv_slider_set_range(U.vol, 0, PLAYER_VOLUME_MAX);
    lv_obj_set_style_bg_color(U.vol, UI_COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(U.vol, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_ext_click_area(U.vol, 24);
    lv_obj_add_event_cb(U.vol, vol_cb, LV_EVENT_ALL, NULL);

    /* transparent, created last: on top of the bar */
    U.catcher = lv_obj_create(U.video_scr);
    lv_obj_remove_style_all(U.catcher);
    lv_obj_set_pos(U.catcher, 0, BAR_Y);
    lv_obj_set_size(U.catcher, SCR_W, BAR_H);
    lv_obj_add_flag(U.catcher, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(U.catcher, catcher_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(U.catcher, long_press_cb, LV_EVENT_LONG_PRESSED, NULL);
}

/* Video tasks: start / end of playback */
static void enter_video(void)
{
    if (!lvgl_port_lock(1000)) {
        return;
    }
    lv_display_t *disp = lv_display_get_default();
    U.main_scr = lv_screen_active();
    U.panel_flush = disp->flush_cb;
    lv_display_set_flush_cb(disp, overlay_flush);
    lv_screen_load(U.video_scr);
    lv_obj_invalidate(U.video_scr);
    U.in_video = true;
    U.dragging = false;
    U.was_menu = false;
    bar_show(true);
    lvgl_port_unlock();
}

static void leave_video(void)
{
    if (!lvgl_port_lock(1000)) {
        return;
    }
    lv_display_t *disp = lv_display_get_default();
    bar_show(false);
    U.in_video = false;
    lv_display_set_flush_cb(disp, U.panel_flush);
    lv_screen_load(U.main_scr);
    lv_obj_invalidate(U.main_scr);
    lvgl_port_unlock();
}

static void update_bar(const video_state_t *st)
{
    char buf[96];
    if (st->menu) {
        snprintf(buf, sizeof(buf), "Menu");
    } else {
        snprintf(buf, sizeof(buf), "Title %d    Chapter %d / %d", st->title, st->chapter, st->chapters);
    }
    ui_set_text(U.bar_info, buf);
    ui_set_text(U.btn_menu, st->menu ? LV_SYMBOL_NEW_LINE : LV_SYMBOL_HOME);
    if (!U.dragging) {
        fmt_ms(buf, sizeof(buf), st->pos_ms);
        ui_set_text(U.pos, buf);
        lv_slider_set_range(U.seek, 0, st->duration_ms / 1000 ? st->duration_ms / 1000 : 1);
        lv_slider_set_value(U.seek, st->pos_ms / 1000, LV_ANIM_OFF);
    }
    fmt_ms(buf, sizeof(buf), st->duration_ms);
    ui_set_text(U.dur, buf);
    ui_set_text(U.btn_play, st->paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    if (!U.vol_dragging) {
        player_status_t ps;
        player_get_status(&ps);
        if (lv_slider_get_value(U.vol) != ps.volume) {
            lv_slider_set_value(U.vol, ps.volume, LV_ANIM_OFF);
        }
    }
    if (U.bar_shown && !st->paused && !U.dragging && esp_timer_get_time() / 1000 > U.hide_at) {
        bar_show(false);
    }
}

/* ------------------------------------------------------------------------ */
/* Title list                                                               */
/* ------------------------------------------------------------------------ */

static void title_cb(lv_event_t *e)
{
    if (ui_released_inside(e)) {
        video_cmd(VCMD_PLAY_TITLE, (intptr_t)lv_event_get_user_data(e), 0);
    }
}

static void play_cb(lv_event_t *e)
{
    if (ui_released_inside(e)) {
        video_cmd(VCMD_FIRST_PLAY, 0, 0);
    }
}

static void eject_cb(lv_event_t *e)
{
    if (ui_released_inside(e)) {
        app_eject_toggle();
    }
}

static void menu_cb(lv_event_t *e)
{
    if (ui_released_inside(e)) {
        ui_menu_open();
    }
}

static lv_obj_t *panel_button(lv_obj_t *parent, int x, int y, int w, int h, const char *text, lv_event_cb_t cb,
                              intptr_t data)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_add_flag(b, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, (void *)data);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &font_text_28, 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static void fill_titles(const dvd_disc_t *d)
{
    lv_obj_clean(U.list);
    U.main_title = 1;
    for (int i = 0; i < d->n_titles; i++) {
        if (d->titles[i].duration_ms > d->titles[U.main_title - 1].duration_ms) {
            U.main_title = i + 1;
        }
    }
    for (int i = 0; i < d->n_titles; i++) {
        const dvd_title_info_t *t = &d->titles[i];
        char buf[64], dur[16];
        if (t->duration_ms) {
            fmt_ms(dur, sizeof(dur), t->duration_ms);
        } else {
            strlcpy(dur, "-", sizeof(dur)); /* its title set isn't loaded yet */
        }
        snprintf(buf, sizeof(buf), "Title %d      %s      %u chapter%s", i + 1, dur, t->chapters,
                 t->chapters == 1 ? "" : "s");
        lv_obj_t *b = lv_list_add_button(U.list, i + 1 == U.main_title ? LV_SYMBOL_PLAY : NULL, buf);
        lv_obj_set_style_text_font(b, &font_text_20, 0);
        lv_obj_add_flag(b, LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_add_event_cb(b, title_cb, LV_EVENT_CLICKED, (void *)(intptr_t)(i + 1));
    }
    ui_set_text_utf8(U.label, d->label[0] ? d->label : "DVD");
    char info[96], dur[16];
    fmt_ms(dur, sizeof(dur), d->titles[U.main_title - 1].duration_ms);
    snprintf(info, sizeof(info), "DVD-Video\n%d title%s\nMain title %s", d->n_titles, d->n_titles == 1 ? "" : "s",
             dur);
    ui_set_text(U.info, info);
    ui_set_text(U.msg, d->css_msg); /* CSS: why scrambled parts can't play (drive region) */
}

void ui_dvd_build(lv_obj_t *scr)
{
    U.panel = lv_obj_create(scr);
    lv_obj_set_pos(U.panel, 0, 0);
    lv_obj_set_size(U.panel, SCR_W, SCR_H);
    lv_obj_set_style_bg_color(U.panel, lv_color_black(), 0);
    lv_obj_set_style_radius(U.panel, 0, 0);
    lv_obj_set_style_border_width(U.panel, 0, 0);
    lv_obj_set_style_pad_all(U.panel, 0, 0);
    lv_obj_remove_flag(U.panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(U.panel, LV_OBJ_FLAG_HIDDEN);

    U.label = ui_make_label(U.panel, &font_text_40, lv_color_white(), 40, 36, 330);
    lv_label_set_long_mode(U.label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    U.info = ui_make_label(U.panel, &font_text_20, UI_COLOR_DIM, 40, 104, 330);
    lv_label_set_long_mode(U.info, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(U.info, LV_SIZE_CONTENT);
    U.play = panel_button(U.panel, 40, 230, 320, 100, LV_SYMBOL_PLAY "  Play", play_cb, 0);
    lv_obj_set_style_bg_color(U.play, UI_COLOR_ACCENT, 0);
    U.msg = ui_make_label(U.panel, &font_text_20, lv_color_hex(0xffb547), 40, 350, 320);
    lv_label_set_long_mode(U.msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(U.msg, LV_SIZE_CONTENT);
    panel_button(U.panel, 40, 490, 150, 70, LV_SYMBOL_EJECT, eject_cb, 0);
    panel_button(U.panel, 210, 490, 150, 70, LV_SYMBOL_SETTINGS, menu_cb, 0);

    U.list = lv_list_create(U.panel);
    lv_obj_set_pos(U.list, 400, 36);
    lv_obj_set_size(U.list, SCR_W - 440, SCR_H - 72);
    lv_obj_set_style_bg_color(U.list, lv_color_hex(0x0d1117), 0);
    lv_obj_set_style_border_width(U.list, 0, 0);

    build_video_screen();
    video_set_ui_hooks(enter_video, leave_video);
}

void ui_dvd_update(void)
{
    const dvd_disc_t *d = video_dvd();
    video_state_t st;
    video_get_state(&st);
    if (d && (d != U.disc_shown || strcmp(d->label, U.label_shown) != 0 || d->info_gen != U.info_shown)) {
        U.info_shown = d->info_gen; /* durations filled in by the background loading */
        fill_titles(d);
        strlcpy(U.label_shown, d->label, sizeof(U.label_shown));
    }
    U.disc_shown = d;
    ui_set_hidden(U.panel, !d);
    if (U.in_video && st.active && st.menu != U.was_menu) {
        U.was_menu = st.menu;
        bar_show(!st.menu);
    }
    if (U.in_video && st.active && (U.bar_shown || st.paused)) {
        update_bar(&st); /* hidden: not redrawn (LVGL runs on the decoder's core) */
    }
}

bool ui_dvd_playing(void)
{
    video_state_t st;
    video_get_state(&st);
    return st.active && !st.paused;
}
