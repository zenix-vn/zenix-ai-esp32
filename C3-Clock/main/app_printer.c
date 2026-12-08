// Printer app. Not connected: pick a printer found on the LAN and enter its Access Code (on the clock or on
// the web page). Connected: choose what the printer detail screen shows, see the links, change printer.
// Short = next / change digit, long = select / next digit, hold = back.
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "ui.h"

typedef enum { M_FIND, M_CODE, M_OPTS } pmode_t;
#define MAXF 3
#define CODE_LEN 8

static pmode_t s_mode;
static lv_obj_t *s_scr, *s_body, *l_toast;
static int s_focus, s_nrows;
static lv_obj_t *rows[10], *rname[10], *rval[10];
static p3d_found_t s_f[MAXF];
static int s_nf = -1;
static char s_code[CODE_LEN + 1];
static int s_pos;
static lv_obj_t *digit[CODE_LEN], *digit_box[CODE_LEN];
static lv_obj_t *l_status1, *l_status2, *s_list;
static bool s_forget_armed;
static int64_t s_toast_ms;
static p3d_status_t s_st;

static const struct { uint16_t bit; const char *name; } OPTS[] = {
    {SHOW_FILE, "Tên file"}, {SHOW_TIME, "Thời gian còn lại"}, {SHOW_LAYER, "Số lớp"},
    {SHOW_TEMP, "Nhiệt độ"}, {SHOW_AMS, "Khay AMS"}, {SHOW_FAN, "Quạt"},
};
#define NOPT 6
#define ROW_FORGET NOPT
#define ROW_WEB (NOPT + 1)

static void toast(const char *m) {
    lv_label_set_text(l_toast, m);
    lv_obj_remove_flag(lv_obj_get_parent(l_toast), LV_OBJ_FLAG_HIDDEN);
    s_toast_ms = esp_timer_get_time() / 1000;
}

static void web_url(char *b, size_t n) {
    state_lock();
    snprintf(b, n, "http://%s", g_state.ip[0] ? g_state.ip : "192.168.4.1");
    state_unlock();
}

static lv_obj_t *qr(lv_obj_t *parent, int x, int y, int size) {
    char url[40];
    web_url(url, sizeof url);
    lv_obj_t *q = lv_qrcode_create(parent);
    lv_qrcode_set_size(q, size);
    lv_qrcode_set_dark_color(q, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(q, lv_color_hex(0xFFFFFF));
    lv_qrcode_update(q, url, strlen(url));
    lv_obj_set_pos(q, x, y);
    lv_obj_set_style_border_color(q, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(q, 4, 0);
    return q;
}

static void row(lv_obj_t *parent, int i, int x, int y, int w, int h, const char *name) {
    rows[i] = ui_box(parent, x, y, w, h, C_CARD, 10);
    rname[i] = ui_label(rows[i], &font_vi_15, C_TEXT, name);
    lv_obj_align(rname[i], LV_ALIGN_LEFT_MID, 10, 0);
    rval[i] = ui_label(rows[i], &font_vi_15, C_ACCENT, "");
    lv_obj_align(rval[i], LV_ALIGN_RIGHT_MID, -10, 0);
}

static void paint_focus(void) {
    for (int i = 0; i < s_nrows; i++) {
        bool f = i == s_focus;
        lv_obj_set_style_bg_color(rows[i], lv_color_hex(f ? C_CARD_HI : C_CARD), 0);
        lv_obj_set_style_border_color(rows[i], lv_color_hex(f ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(rows[i], f ? 2 : 1, 0);
    }
    if (s_mode == M_OPTS && s_nrows) lv_obj_scroll_to_view(rows[s_focus], LV_ANIM_ON);
}

/* ---------------- find ---------------- */
static void build_find(void) {
    lv_obj_t *t = ui_label(s_body, &font_vi_15, C_SUB, "Máy in Bambu Lab trong mạng:");
    lv_obj_set_pos(t, 10, 0);
    s_nf = p3d_found(s_f, MAXF);
    s_nrows = 0;
    for (int i = 0; i < s_nf; i++) {
        row(s_body, s_nrows, 8, 22 + s_nrows * 36, 196, 32, s_f[i].name[0] ? s_f[i].name : "Bambu Lab");
        lv_label_set_text(rval[s_nrows], s_f[i].ip);
        lv_obj_set_style_text_color(rval[s_nrows], lv_color_hex(C_SUB), 0);
        s_nrows++;
    }
    if (!s_nf) {
        lv_obj_t *w = ui_label(s_body, &font_vi_15, C_DIM, "Đang tìm...\nMáy in cần bật LAN Only\nvà cùng mạng WiFi.");
        lv_obj_set_pos(w, 12, 64);
        lv_obj_set_style_text_line_space(w, 4, 0);
    }
    row(s_body, s_nrows, 8, 22 + s_nrows * 36, 196, 32, "Nhập trên web");
    lv_label_set_text(rval[s_nrows], "QR");
    s_nrows++;
    qr(s_body, 220, 6, 84);
    char b[40];
    web_url(b, sizeof b);
    lv_obj_t *u = ui_label(s_body, &font_vi_15, C_SUB, b);
    lv_obj_set_width(u, 108);
    lv_obj_set_style_text_align(u, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(u, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(u, 208, 102);
    if (s_focus >= s_nrows) s_focus = 0;
    paint_focus();
}

/* ---------------- access code ---------------- */
static void paint_code(void) {
    char c[2] = {0};
    for (int i = 0; i < CODE_LEN; i++) {
        c[0] = s_code[i] ? s_code[i] : ' ';
        lv_label_set_text(digit[i], c);
        lv_obj_center(digit[i]);
        bool f = i == s_pos;
        lv_obj_set_style_border_color(digit_box[i], lv_color_hex(f ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(digit_box[i], f ? 2 : 1, 0);
        lv_obj_set_style_bg_color(digit_box[i], lv_color_hex(f ? C_CARD_HI : C_CARD), 0);
    }
}

static void build_code(void) {
    p3d_cfg_t c = p3d_get_cfg();
    char b[80];
    snprintf(b, sizeof b, "Access Code của máy in %s", c.serial);
    lv_obj_t *t = ui_label(s_body, &font_vi_15, C_SUB, b);
    lv_obj_set_width(t, 300);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(t, 10, 0);
    for (int i = 0; i < CODE_LEN; i++) {
        digit_box[i] = ui_box(s_body, 12 + i * 37, 26, 32, 42, C_CARD, 8);
        digit[i] = ui_label(digit_box[i], &font_vi_20, C_TEXT, "");
    }
    lv_obj_t *h = ui_label(s_body, &font_vi_15, C_SUB, "Nhấn: đổi số · Giữ: ô tiếp theo\nMã có chữ cái? Nhập trên web:");
    lv_obj_set_pos(h, 10, 80);
    lv_obj_set_style_text_line_space(h, 4, 0);
    web_url(b, sizeof b);
    lv_obj_t *u = ui_label(s_body, &font_vi_20, C_ACCENT, b);
    lv_obj_set_pos(u, 10, 124);
    qr(s_body, 240, 82, 64);
    paint_code();
}

/* ---------------- options ---------------- */
static void paint_opts(void) {
    p3d_cfg_t c = p3d_get_cfg();
    p3d_status(&s_st);
    char b[96];
    snprintf(b, sizeof b, "%s · %s", c.serial, c.ip);
    lv_label_set_text(l_status1, b);
    cloud_link_t cl = cloud_link();
    snprintf(b, sizeof b, "Máy in: %s · Server: %s", s_st.connected ? "Đã kết nối" : "Đang kết nối",
             cl == CLOUD_ONLINE ? "Đã kết nối" : cl == CLOUD_CONNECTING ? "Đang kết nối" : "Chưa có token");
    lv_label_set_text(l_status2, b);
    lv_obj_set_style_text_color(l_status2, lv_color_hex(s_st.connected && cl == CLOUD_ONLINE ? C_OK : C_WARN), 0);
    for (int i = 0; i < NOPT; i++) {
        bool on = c.show & OPTS[i].bit;
        lv_label_set_text(rval[i], on ? "Hiện" : "Ẩn");
        lv_obj_set_style_text_color(rval[i], lv_color_hex(on ? C_ACCENT : C_DIM), 0);
    }
    lv_label_set_text(rval[ROW_FORGET], s_forget_armed ? "Giữ lần nữa" : "");
    lv_obj_set_style_text_color(rval[ROW_FORGET], lv_color_hex(C_BAD), 0);
    web_url(b, sizeof b);
    lv_label_set_text(rval[ROW_WEB], b + 7);
}

static void build_opts(void) {
    l_status1 = ui_label(s_body, &font_vi_15, C_TEXT, "");
    lv_obj_set_pos(l_status1, 12, 0);
    l_status2 = ui_label(s_body, &font_vi_15, C_OK, "");
    lv_obj_set_pos(l_status2, 12, 20);
    s_list = lv_obj_create(s_body);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, 0, 44);
    lv_obj_set_size(s_list, SCR_W, 140);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    s_nrows = 0;
    for (int i = 0; i < NOPT; i++) row(s_list, s_nrows++, 8, i * 34, 304, 30, OPTS[i].name);
    row(s_list, s_nrows++, 8, ROW_FORGET * 34, 304, 30, "Đổi máy in");
    row(s_list, s_nrows++, 8, ROW_WEB * 34, 304, 30, "Cấu hình web");
    if (s_focus >= s_nrows) s_focus = 0;
    paint_opts();
    paint_focus();
}

/* ---------------- screen ---------------- */
static void build(void) {
    if (s_body) lv_obj_delete(s_body);
    s_body = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_body);
    lv_obj_set_pos(s_body, 0, 34);
    lv_obj_set_size(s_body, SCR_W, 186);
    lv_obj_move_background(s_body);
    s_forget_armed = false;
    p3d_cfg_t c = p3d_get_cfg();
    if (p3d_configured()) s_mode = M_OPTS;
    else if (c.ip[0] && c.serial[0]) s_mode = M_CODE;
    else s_mode = M_FIND;
    if (s_mode == M_FIND) build_find();
    else if (s_mode == M_CODE) build_code();
    else build_opts();
}

static void create(lv_obj_t *scr) {
    s_scr = scr;
    s_body = NULL;
    s_focus = 0;
    s_pos = 0;
    s_toast_ms = 0;
    memset(s_code, 0, sizeof s_code);
    ui_title(scr, "Máy in");
    ui_hint(scr, "Nhấn: tiếp · Giữ: chọn · Giữ lâu: quay lại");
    build();
    lv_obj_t *tb = ui_box(scr, 40, 150, 240, 30, 0x0B1222, 15);   // created last: stays on top
    lv_obj_set_style_border_color(tb, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_width(tb, 1, 0);
    l_toast = ui_label(tb, &font_vi_15, C_TEXT, "");
    lv_obj_set_width(l_toast, 230);
    lv_obj_set_style_text_align(l_toast, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l_toast, LV_LABEL_LONG_DOT);
    lv_obj_center(l_toast);
    lv_obj_add_flag(tb, LV_OBJ_FLAG_HIDDEN);
}

static void destroy(void) { s_body = NULL; }

static void tick(void) {
    if (s_toast_ms && esp_timer_get_time() / 1000 - s_toast_ms > 2500) {
        lv_obj_add_flag(lv_obj_get_parent(l_toast), LV_OBJ_FLAG_HIDDEN);
        s_toast_ms = 0;
    }
    if (s_mode == M_OPTS) {
        if (!p3d_configured()) build();
        else paint_opts();
    } else if (p3d_configured()) {
        build();   // saved from the web page meanwhile
    } else if (s_mode == M_FIND) {
        p3d_found_t f[MAXF];
        if (p3d_found(f, MAXF) != s_nf) build();
    }
}

static bool on_btn(btn_evt_t e) {
    if (s_mode == M_CODE) {
        if (e == BTN_SHORT) {
            char c = s_code[s_pos];
            s_code[s_pos] = c >= '0' && c < '9' ? c + 1 : '0';
            paint_code();
            return true;
        }
        if (e == BTN_LONG) {
            if (!s_code[s_pos]) s_code[s_pos] = '0';
            if (++s_pos < CODE_LEN) { paint_code(); return true; }
            p3d_set_printer(NULL, NULL, s_code);
            build();
            toast("Đã lưu, đang kết nối máy in...");
            return true;
        }
        p3d_forget();   // hold: back to the printer list
        s_focus = 0;
        build();
        return true;
    }
    if (e == BTN_SHORT) {
        s_focus = (s_focus + 1) % s_nrows;
        s_forget_armed = false;
        paint_focus();
        if (s_mode == M_OPTS) paint_opts();
        return true;
    }
    if (e != BTN_LONG) return false;
    if (s_mode == M_FIND) {
        if (s_focus < s_nf) {
            p3d_set_printer(s_f[s_focus].ip, s_f[s_focus].serial, "");
            s_pos = 0;
            memset(s_code, 0, sizeof s_code);
            build();
        } else toast("Quét mã QR bằng điện thoại cùng mạng WiFi");
        return true;
    }
    p3d_cfg_t c = p3d_get_cfg();
    if (s_focus < NOPT) {
        c.show ^= OPTS[s_focus].bit;
        p3d_set_show(c.show);
        int rows_on = !!(c.show & SHOW_TEMP) + !!(c.show & SHOW_AMS) + !!(c.show & SHOW_FAN);
        if (rows_on > 2 && (OPTS[s_focus].bit & (SHOW_TEMP | SHOW_AMS | SHOW_FAN)) && (c.show & OPTS[s_focus].bit))
            toast("Màn chi tiết chỉ đủ chỗ cho 2 hàng");
    } else if (s_focus == ROW_FORGET) {
        if (s_forget_armed) { p3d_forget(); s_focus = 0; build(); return true; }
        s_forget_armed = true;
    } else {
        toast("Mở trên điện thoại/máy tính cùng mạng");
    }
    paint_opts();
    return true;
}

const screen_t APP_PRINTER = {.create = create, .destroy = destroy, .tick = tick, .on_btn = on_btn};
