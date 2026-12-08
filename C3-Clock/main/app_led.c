// LED ring app: live preview of the ring on the left, five options on the right.
// Short = next option, long = change it, hold = back. Options that do not apply to the mode are skipped.
#include <math.h>
#include <stdio.h>
#include "ui.h"

#define NROWS  5
#define RING_X 80
#define RING_Y 126
#define RING_R 62
#define DOT    8
#define COL_X  158
#define COL_W  152

enum { ROW_MODE, ROW_LEVEL, ROW_COLOR, ROW_SPEED, ROW_TIMER };
static const char *NAMES[NROWS] = {"Chế độ", "Độ sáng", "Màu", "Tốc độ", "Hẹn tắt"};

static lv_obj_t *dots[LED_COUNT], *rows[NROWS], *rnames[NROWS], *vals[NROWS], *swatch, *s_mode, *s_status;
static int s_focus;

static bool row_enabled(int r, const led_cfg_t *c) {
    if (r == ROW_COLOR) return led_mode_uses_color(c->mode);
    if (r == ROW_SPEED) return led_mode_uses_speed(c->mode);
    return true;
}

static void refresh(void) {
    led_cfg_t c = led_get_cfg();
    lv_label_set_text(vals[ROW_MODE], led_mode_text(c.mode));
    lv_label_set_text(vals[ROW_LEVEL], led_level_text(c.level));
    lv_label_set_text(vals[ROW_COLOR], led_color_text(c.color));
    lv_label_set_text(vals[ROW_SPEED], led_speed_text(c.speed));
    lv_label_set_text(vals[ROW_TIMER], led_timer_text(c.timer));
    lv_obj_set_style_bg_color(swatch, lv_color_hex(led_color_hex(c.color)), 0);
    lv_label_set_text(s_mode, led_mode_text(c.mode));
    for (int i = 0; i < NROWS; i++) {
        bool f = i == s_focus, on = row_enabled(i, &c);
        lv_obj_set_style_bg_color(rows[i], lv_color_hex(f ? C_CARD_HI : C_CARD), 0);
        lv_obj_set_style_border_color(rows[i], lv_color_hex(f ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(rows[i], f ? 2 : 1, 0);
        lv_obj_set_style_text_color(rnames[i], lv_color_hex(on ? C_TEXT : C_DIM), 0);
        lv_obj_set_style_text_color(vals[i], lv_color_hex(on ? C_ACCENT : C_DIM), 0);
    }
    lv_obj_set_style_bg_opa(swatch, row_enabled(ROW_COLOR, &c) ? LV_OPA_COVER : LV_OPA_30, 0);
}

static void tick(void) {
    uint32_t px[LED_COUNT];
    led_preview(px);
    for (int i = 0; i < LED_COUNT; i++)
        lv_obj_set_style_bg_color(dots[i], lv_color_hex(px[i] ? px[i] : 0x1E293B), 0);
    led_cfg_t c = led_get_cfg();
    char b[32];
    int left = led_remaining_s();
    if (led_asleep()) snprintf(b, sizeof b, "Đã hẹn giờ tắt");
    else if (!c.level) snprintf(b, sizeof b, "Đèn đang tắt");
    else if (left) snprintf(b, sizeof b, "Tắt sau %d:%02d", left / 60, left % 60);
    else snprintf(b, sizeof b, "Sáng %s", led_level_text(c.level));
    lv_label_set_text(s_status, b);
}

static void create(lv_obj_t *scr) {
    ui_title(scr, "Đèn LED");
    // ring preview, laid out like the real ring: LED 0 (wire joint) at 6 o'clock, clockwise
    for (int i = 0; i < LED_COUNT; i++) {
        float a = (i - 22.5f) * (2 * (float)M_PI / LED_COUNT);
        int x = RING_X + (int)lroundf(RING_R * sinf(a)) - DOT / 2;
        int y = RING_Y - (int)lroundf(RING_R * cosf(a)) - DOT / 2;
        dots[i] = ui_box(scr, x, y, DOT, DOT, 0x1E293B, DOT / 2);
    }
    s_mode = ui_label(scr, &font_vi_20, C_TEXT, "");
    lv_obj_set_width(s_mode, 2 * RING_R - 16);
    lv_obj_set_style_text_align(s_mode, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_mode, RING_X - RING_R + 8, RING_Y - 22);
    s_status = ui_label(scr, &font_vi_15, C_SUB, "");
    lv_obj_set_width(s_status, 2 * RING_R - 16);
    lv_obj_set_style_text_align(s_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_status, RING_X - RING_R + 8, RING_Y + 6);

    for (int i = 0; i < NROWS; i++) {
        rows[i] = ui_box(scr, COL_X, 36 + i * 36, COL_W, 32, C_CARD, 10);
        rnames[i] = ui_label(rows[i], &font_vi_15, C_TEXT, NAMES[i]);
        lv_obj_align(rnames[i], LV_ALIGN_LEFT_MID, 10, 0);
        vals[i] = ui_label(rows[i], &font_vi_15, C_ACCENT, "");
        lv_obj_align(vals[i], LV_ALIGN_RIGHT_MID, -10, 0);
    }
    swatch = ui_box(rows[ROW_COLOR], 52, 10, 12, 12, 0xFFFFFF, 6);
    refresh();
    tick();
    ui_hint(scr, "Nhấn: mục tiếp · Giữ: đổi · Giữ lâu: quay lại");
}

static void destroy(void) {}

static bool on_btn(btn_evt_t e) {
    led_cfg_t c = led_get_cfg();
    if (e == BTN_SHORT) {
        do s_focus = (s_focus + 1) % NROWS; while (!row_enabled(s_focus, &c));
        refresh();
        return true;
    }
    if (e != BTN_LONG) return false;
    switch (s_focus) {
        case ROW_MODE: c.mode = (c.mode + 1) % LED_MODES; break;
        case ROW_LEVEL: c.level = (c.level + 1) % LED_LEVELS; break;
        case ROW_COLOR: c.color = (c.color + 1) % LED_COLORS; break;
        case ROW_SPEED: c.speed = (c.speed + 1) % LED_SPEEDS; break;
        case ROW_TIMER: c.timer = (c.timer + 1) % LED_TIMERS; break;
    }
    led_set_cfg(c);
    refresh();
    tick();
    return true;
}

// stays open while the user watches the ring (no auto-return to Home)
const screen_t APP_LED = {.create = create, .destroy = destroy, .tick = tick, .on_btn = on_btn, .no_auto_home = true};
