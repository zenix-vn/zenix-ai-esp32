// Printer detail screen, the second screen after Home. What it shows is chosen in the Printer app.
// Short = Apps, long = controls (short = next, long = run, hold = leave), hold = Home.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_timer.h"
#include "ui.h"

enum { BT_PAUSE, BT_LIGHT, BT_SPEED, BT_STOP, NBTN };
enum { ROW_TEMP, ROW_AMS, ROW_FAN, NROW };
static const char *SPEED_TXT[5] = {"", "Êm", "Chuẩn", "Thể thao", "Tốc độ"};
#define ROW_Y0 156
#define ROW_H  30

static lv_obj_t *s_arc, *l_pct, *l_pctsym, *l_state, *l_task, *l_left, *l_eta, *l_layer, *l_alert;
static lv_obj_t *row[NROW], *chip_l[NROW][4], *chip[NROW][4], *swatch[4];
static lv_obj_t *ctrl, *btn[NBTN], *btn_l[NBTN], *s_cover, *l_cover_t, *l_cover_s, *s_toast, *l_toast, *l_hint;
static bool s_ctrl;
static int s_focus;
static int64_t s_stop_armed;
static p3d_status_t s_st;   // big: keep it off the stack

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool btn_enabled(int i, const p3d_status_t *p) {
    if (i == BT_LIGHT) return p->connected;
    return p3d_printing(p);
}

static void set_hint(void) {
    lv_label_set_text(l_hint, s_ctrl ? "Nhấn: nút tiếp · Giữ: chọn · Giữ lâu: thoát"
                                     : "Nhấn: Ứng dụng · Giữ: điều khiển · Giữ lâu: Home");
}

static void refresh_buttons(const p3d_status_t *p) {
    bool armed = s_stop_armed && now_ms() - s_stop_armed < 5000;
    if (!armed) s_stop_armed = 0;
    lv_label_set_text(btn_l[BT_PAUSE], !strcmp(p->state, "PAUSE") ? "Tiếp tục" : "Tạm dừng");
    lv_label_set_text(btn_l[BT_LIGHT], p->light ? "Đèn: Bật" : "Đèn: Tắt");
    lv_label_set_text(btn_l[BT_SPEED], SPEED_TXT[p->spd >= 1 && p->spd <= 4 ? p->spd : 2]);
    lv_label_set_text(btn_l[BT_STOP], armed ? "Giữ lần nữa" : "Dừng in");
    for (int i = 0; i < NBTN; i++) {
        bool f = s_ctrl && i == s_focus, on = btn_enabled(i, p);
        lv_obj_set_style_bg_color(btn[i], lv_color_hex(f ? C_CARD_HI : C_CARD), 0);
        lv_obj_set_style_border_color(btn[i], lv_color_hex(f ? (i == BT_STOP && armed ? C_BAD : C_ACCENT) : C_BORDER), 0);
        lv_obj_set_style_border_width(btn[i], f ? 2 : 1, 0);
        lv_obj_set_style_text_color(btn_l[i], lv_color_hex(!on ? C_DIM : i == BT_STOP ? C_BAD : C_TEXT), 0);
    }
}

static uint32_t tray_rgb(const char *c) {
    char h[7] = {0};
    memcpy(h, c, strlen(c) >= 6 ? 6 : strlen(c));
    return h[0] ? (uint32_t)strtoul(h, NULL, 16) : 0x334155;
}

static void fill_rows(const p3d_status_t *p, uint16_t show) {
    char b[40];
    // temperatures
    snprintf(b, sizeof b, "Đầu %.0f/%.0f°", p->noz, p->nozT); lv_label_set_text(chip_l[ROW_TEMP][0], b);
    snprintf(b, sizeof b, "Bàn %.0f/%.0f°", p->bed, p->bedT); lv_label_set_text(chip_l[ROW_TEMP][1], b);
    snprintf(b, sizeof b, "Buồng %.0f°", p->cham); lv_label_set_text(chip_l[ROW_TEMP][2], b);
    // fans
    snprintf(b, sizeof b, "Quạt in %d%%", p->fan_part); lv_label_set_text(chip_l[ROW_FAN][0], b);
    snprintf(b, sizeof b, "Phụ %d%%", p->fan_aux); lv_label_set_text(chip_l[ROW_FAN][1], b);
    snprintf(b, sizeof b, "Buồng %d%%", p->fan_cham); lv_label_set_text(chip_l[ROW_FAN][2], b);
    // first AMS unit, or the external spool
    for (int t = 0; t < 4; t++) {
        const p3d_tray_t *tr = p->ams_count ? &p->tray[t] : t == 0 ? &p->vt : NULL;
        bool vis = tr && (p->ams_count || tr->present);
        if (!vis) { lv_obj_add_flag(chip[ROW_AMS][t], LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_remove_flag(chip[ROW_AMS][t], LV_OBJ_FLAG_HIDDEN);
        if (!tr->present) snprintf(b, sizeof b, "Trống");
        else if (tr->remain >= 0) snprintf(b, sizeof b, "%s %d%%", tr->type, tr->remain);
        else snprintf(b, sizeof b, "%s", tr->type);
        lv_label_set_text(chip_l[ROW_AMS][t], b);
        lv_obj_set_style_bg_color(swatch[t], lv_color_hex(tray_rgb(tr->color)), 0);
        lv_obj_set_style_bg_opa(swatch[t], tr->present ? LV_OPA_COVER : LV_OPA_20, 0);
        bool active = p->ams_count && p->tray_now == t;
        lv_obj_set_style_border_color(chip[ROW_AMS][t], lv_color_hex(active ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(chip[ROW_AMS][t], active ? 2 : 1, 0);
    }
    // stack the chosen rows under the ring (two fit); the control bar takes their place
    static const uint16_t BIT[NROW] = {SHOW_TEMP, SHOW_AMS, SHOW_FAN};
    int slot = 0;
    for (int r = 0; r < NROW; r++) {
        bool on = !s_ctrl && (show & BIT[r]) && slot < 2;
        if (on) { lv_obj_set_y(row[r], ROW_Y0 + slot++ * ROW_H); lv_obj_remove_flag(row[r], LV_OBJ_FLAG_HIDDEN); }
        else lv_obj_add_flag(row[r], LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ctrl) lv_obj_remove_flag(ctrl, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ctrl, LV_OBJ_FLAG_HIDDEN);
}

static void tick(void) {
    p3d_status_t *p = &s_st;
    p3d_status(p);
    p3d_cfg_t cfg = p3d_get_cfg();
    app_state_t st;
    state_lock(); st = g_state; state_unlock();
    char b[240];
    uint32_t col;
    const char *stxt = p3d_state_text(p, &col);

    bool live = p->connected && p->have_data;
    if (!live) {
        lv_obj_remove_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(l_cover_t, stxt);
        lv_obj_set_style_text_color(l_cover_t, lv_color_hex(col), 0);
        if (!p3d_configured()) snprintf(b, sizeof b, "Vào Ứng dụng › Máy in để kết nối\nmáy in Bambu Lab trong mạng LAN.");
        else snprintf(b, sizeof b, "Máy in %s\nKiểm tra máy in đã bật LAN Only + Developer mode\nvà Access Code đúng.", cfg.ip);
        lv_label_set_text(l_cover_s, b);
    } else {
        lv_obj_add_flag(s_cover, LV_OBJ_FLAG_HIDDEN);
    }

    bool printing = p3d_printing(p), done = !strcmp(p->state, "FINISH");
    int pct = p->pct < 0 ? 0 : p->pct > 100 ? 100 : p->pct;
    if (done) pct = 100;
    else if (!printing) pct = 0;
    lv_arc_set_value(s_arc, pct);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(col), LV_PART_INDICATOR);
    snprintf(b, sizeof b, "%d", pct);
    lv_label_set_text(l_pct, b);
    lv_obj_align(l_pct, LV_ALIGN_CENTER, -6, -8);
    lv_obj_align_to(l_pctsym, l_pct, LV_ALIGN_OUT_RIGHT_TOP, 1, 6);
    lv_label_set_text(l_state, stxt);
    lv_obj_set_style_text_color(l_state, lv_color_hex(col), 0);

    // right column, stacked from the top with only the chosen items
    int y = 38;
    bool alert = g_p3d_alert.level && now_ms() - g_p3d_alert.ms < 30 * 60000;
    if (alert || p->hms) {
        if (alert) snprintf(b, sizeof b, "%s: %s", g_p3d_alert.title, g_p3d_alert.text);
        else snprintf(b, sizeof b, "Máy in báo %d cảnh báo (HMS)", p->hms);
        lv_label_set_text(l_alert, b);
        lv_obj_set_y(l_alert, y);
        lv_obj_remove_flag(l_alert, LV_OBJ_FLAG_HIDDEN);
        y += 40;
    } else lv_obj_add_flag(l_alert, LV_OBJ_FLAG_HIDDEN);
    if (cfg.show & SHOW_FILE) {
        lv_label_set_text(l_task, p->task[0] ? p->task : "Không có lệnh in");
        lv_obj_set_y(l_task, y);
        lv_obj_remove_flag(l_task, LV_OBJ_FLAG_HIDDEN);
        y += 40;
    } else lv_obj_add_flag(l_task, LV_OBJ_FLAG_HIDDEN);
    if ((cfg.show & SHOW_TIME) && y < 120) {
        if (printing) {
            if (p->remain >= 60) snprintf(b, sizeof b, "Còn %d giờ %d phút", p->remain / 60, p->remain % 60);
            else snprintf(b, sizeof b, "Còn %d phút", p->remain);
        } else snprintf(b, sizeof b, "%s", stxt);
        lv_label_set_text(l_left, b);
        lv_obj_set_y(l_left, y);
        lv_obj_remove_flag(l_left, LV_OBJ_FLAG_HIDDEN);
        y += 26;
        if (printing && st.time_synced && y < 130) {
            time_t end = time(NULL) + p->remain * 60;
            struct tm tm;
            char hm[12];
            localtime_r(&end, &tm);
            ui_fmt_hm(hm, sizeof hm, &tm);
            snprintf(b, sizeof b, "Xong lúc %s", hm);
            lv_label_set_text(l_eta, b);
            lv_obj_set_y(l_eta, y);
            lv_obj_remove_flag(l_eta, LV_OBJ_FLAG_HIDDEN);
            y += 22;
        } else lv_obj_add_flag(l_eta, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(l_left, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(l_eta, LV_OBJ_FLAG_HIDDEN);
    }
    if ((cfg.show & SHOW_LAYER) && printing && y < 134) {
        snprintf(b, sizeof b, "Lớp %d / %d", p->layer, p->layers);
        lv_label_set_text(l_layer, b);
        lv_obj_set_y(l_layer, y);
        lv_obj_remove_flag(l_layer, LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(l_layer, LV_OBJ_FLAG_HIDDEN);

    fill_rows(p, cfg.show);

    char m[64];
    if (p3d_get_msg(m, sizeof m)) {
        lv_label_set_text(l_toast, m);
        lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    refresh_buttons(p);
}

static lv_obj_t *col_label(lv_obj_t *scr, const lv_font_t *f, uint32_t c, int h) {
    lv_obj_t *l = ui_label(scr, f, c, "");
    lv_obj_set_pos(l, 130, 38);
    lv_obj_set_width(l, 182);
    if (h) lv_obj_set_height(l, h);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    return l;
}

static void create(lv_obj_t *scr) {
    ui_title(scr, "Máy in 3D");
    s_ctrl = false;
    s_focus = 0;
    s_stop_armed = 0;

    s_arc = lv_arc_create(scr);
    lv_obj_set_size(s_arc, 112, 112);
    lv_obj_set_pos(s_arc, 8, 38);
    lv_arc_set_rotation(s_arc, 270);
    lv_arc_set_bg_angles(s_arc, 0, 360);
    lv_arc_set_range(s_arc, 0, 100);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(C_BORDER), LV_PART_MAIN);
    l_pct = ui_label(s_arc, &font_temp_44, C_TEXT, "0");
    l_pctsym = ui_label(s_arc, &font_vi_20, C_SUB, "%");
    l_state = ui_label(s_arc, &font_vi_15, C_SUB, "");
    lv_obj_align(l_state, LV_ALIGN_CENTER, 0, 24);

    l_alert = col_label(scr, &font_vi_15, C_BAD, 38);
    l_task = col_label(scr, &font_vi_15, C_SUB, 38);
    l_left = col_label(scr, &font_vi_20, C_TEXT, 0);
    l_eta = col_label(scr, &font_vi_15, C_SUB, 0);
    l_layer = col_label(scr, &font_vi_15, C_SUB, 0);

    for (int r = 0; r < NROW; r++) {
        row[r] = lv_obj_create(scr);
        lv_obj_remove_style_all(row[r]);
        lv_obj_set_size(row[r], SCR_W, ROW_H - 4);
        lv_obj_set_pos(row[r], 0, ROW_Y0);
        int n = r == ROW_AMS ? 4 : 3, w = r == ROW_AMS ? 73 : 98, gap = r == ROW_AMS ? 3 : 4;
        for (int i = 0; i < n; i++) {
            chip[r][i] = ui_box(row[r], 8 + i * (w + gap), 0, w, ROW_H - 4, C_CARD, 8);
            lv_obj_set_style_border_color(chip[r][i], lv_color_hex(C_BORDER), 0);
            lv_obj_set_style_border_width(chip[r][i], 1, 0);
            chip_l[r][i] = ui_label(chip[r][i], &font_vi_15, C_SUB, "");
            if (r == ROW_AMS) {
                swatch[i] = ui_box(chip[r][i], 6, 7, 12, 12, 0x334155, 6);
                lv_obj_align(chip_l[r][i], LV_ALIGN_LEFT_MID, 22, 0);
                lv_obj_set_width(chip_l[r][i], w - 26);
                lv_label_set_long_mode(chip_l[r][i], LV_LABEL_LONG_CLIP);
            } else lv_obj_center(chip_l[r][i]);
        }
    }

    ctrl = lv_obj_create(scr);
    lv_obj_remove_style_all(ctrl);
    lv_obj_set_size(ctrl, SCR_W, 34);
    lv_obj_set_pos(ctrl, 0, 182);
    for (int i = 0; i < NBTN; i++) {
        btn[i] = ui_box(ctrl, 8 + i * 77, 0, 73, 32, C_CARD, 10);
        btn_l[i] = ui_label(btn[i], &font_vi_15, C_TEXT, "");
        lv_obj_center(btn_l[i]);
    }

    s_toast = ui_box(scr, 50, 150, 220, 28, 0x0B1222, 14);
    lv_obj_set_style_border_color(s_toast, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_width(s_toast, 1, 0);
    l_toast = ui_label(s_toast, &font_vi_15, C_TEXT, "");
    lv_obj_set_width(l_toast, 210);
    lv_obj_set_style_text_align(l_toast, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l_toast, LV_LABEL_LONG_DOT);
    lv_obj_center(l_toast);

    s_cover = ui_box(scr, 0, 32, SCR_W, SCR_H - 54, C_BG_BOT, 0);
    l_cover_t = ui_label(s_cover, &font_vi_20, C_TEXT, "");
    lv_obj_align(l_cover_t, LV_ALIGN_TOP_MID, 0, 40);
    l_cover_s = ui_label(s_cover, &font_vi_15, C_SUB, "");
    lv_obj_set_width(l_cover_s, 300);
    lv_obj_set_style_text_align(l_cover_s, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(l_cover_s, 4, 0);
    lv_obj_align(l_cover_s, LV_ALIGN_TOP_MID, 0, 78);

    l_hint = ui_label(scr, &font_vi_15, C_DIM, "");
    lv_obj_align(l_hint, LV_ALIGN_BOTTOM_LEFT, 12, -3);
    set_hint();
    tick();
}

static bool on_btn(btn_evt_t e) {
    p3d_status_t *p = &s_st;
    p3d_status(p);
    if (!s_ctrl) {
        if (e == BTN_SHORT) { ui_go(&SCR_APPS, LV_SCREEN_LOAD_ANIM_MOVE_LEFT); return true; }
        if (e == BTN_LONG) { s_ctrl = true; s_focus = 0; set_hint(); tick(); return true; }
        return false;   // hold -> Home
    }
    if (e == BTN_HOLD) { s_ctrl = false; s_stop_armed = 0; set_hint(); tick(); return true; }
    if (e == BTN_SHORT) {
        s_focus = (s_focus + 1) % NBTN;
        s_stop_armed = 0;
        refresh_buttons(p);
        return true;
    }
    if (!btn_enabled(s_focus, p)) { p3d_msg(p->connected ? "Chỉ dùng được khi đang in" : "Máy in chưa kết nối"); tick(); return true; }
    switch (s_focus) {
        case BT_PAUSE: p3d_cmd(!strcmp(p->state, "PAUSE") ? "resume" : "pause", 0); break;
        case BT_LIGHT: p3d_cmd("light", !p->light); break;
        case BT_SPEED: p3d_cmd("speed", p->spd >= 4 || p->spd < 1 ? 1 : p->spd + 1); break;
        case BT_STOP:
            if (s_stop_armed) { s_stop_armed = 0; p3d_cmd("stop", 0); }
            else s_stop_armed = now_ms();
            break;
    }
    tick();
    return true;
}

// stays up while a print runs: no automatic return to Home
const screen_t SCR_PRINTER = {.create = create, .tick = tick, .on_btn = on_btn, .no_auto_home = true};
