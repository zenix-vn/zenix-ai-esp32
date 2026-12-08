// Bambu Lab P2S on the LAN: MQTT client (mqtts://<ip>:8883, user bblp, password = access code, Developer
// mode), SSDP discovery of printers, and the settings page. Status parsing is ported from the P2S Bridge
// firmware so the server receives exactly the same status format.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "json_walk.h"
#include "lwip/sockets.h"
#include "mqtt_client.h"
#include "nvs.h"

#define DEF_SERVER "wss://bambu.zenix.vn/ws/device"
#define MAX_MSG    24576
#define NFOUND     4

static const char *TAG = "p3d";
static p3d_cfg_t s_cfg;
static p3d_status_t s_ps;
static SemaphoreHandle_t s_lock;            // guards s_cfg, s_ps, s_found, s_msg
static esp_mqtt_client_handle_t s_mqtt;
static SemaphoreHandle_t s_mqtt_lock;       // guards s_mqtt against publish during restart
static char s_topic_report[64], s_topic_req[64], s_uri[64], s_cid[32], s_code[16];
static char *s_rx;
static int s_rx_len;
static uint32_t s_seq_id = 100;
static p3d_found_t s_found[NFOUND];
static char s_msg[64];
static int64_t s_msg_ms;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
#define LOCK() xSemaphoreTake(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_lock)

/* ---------------- config ---------------- */
static void cfg_load(void) {
    memset(&s_cfg, 0, sizeof s_cfg);
    strcpy(s_cfg.server, DEF_SERVER);
    s_cfg.show = SHOW_DEFAULT;
    nvs_handle_t h;
    if (nvs_open("p3d", NVS_READWRITE, &h) != ESP_OK) return;
    // keys of the earlier server-polling client (admin password, session cookie): never needed again
    nvs_erase_key(h, "pass");
    nvs_erase_key(h, "tok");
    nvs_erase_key(h, "url");
    size_t n;
    n = sizeof s_cfg.ip; nvs_get_str(h, "ip", s_cfg.ip, &n);
    n = sizeof s_cfg.serial; nvs_get_str(h, "sn", s_cfg.serial, &n);
    n = sizeof s_cfg.code; nvs_get_str(h, "code", s_cfg.code, &n);
    n = sizeof s_cfg.server; if (nvs_get_str(h, "srv", s_cfg.server, &n) != ESP_OK || !s_cfg.server[0]) strcpy(s_cfg.server, DEF_SERVER);
    n = sizeof s_cfg.token; nvs_get_str(h, "dtok", s_cfg.token, &n);
    nvs_get_u16(h, "show", &s_cfg.show);
    nvs_commit(h);
    nvs_close(h);
}

static void cfg_save(void) {
    nvs_handle_t h;
    if (nvs_open("p3d", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ip", s_cfg.ip);
    nvs_set_str(h, "sn", s_cfg.serial);
    nvs_set_str(h, "code", s_cfg.code);
    nvs_set_str(h, "srv", s_cfg.server);
    nvs_set_str(h, "dtok", s_cfg.token);
    nvs_set_u16(h, "show", s_cfg.show);
    nvs_commit(h);
    nvs_close(h);
}

/* ---------------- report parsing (from the P2S Bridge firmware) ---------------- */
typedef struct {
    char command[24];
    bool has_info;
    char light_node[4][20], light_mode[4][12];
} parse_ctx_t;

static int fan_pct(const char *v) {
    int p = (atoi(v) * 100 + 7) / 15;   // 0..15 -> %, rounded to 10
    return (p + 5) / 10 * 10;
}

static bool key_is(const jw_path_t *p, int i, const char *k) {
    size_t l = strlen(k);
    return i >= 0 && i < p->depth && p->key[i] && p->klen[i] == (short)l && !memcmp(p->key[i], k, l);
}

static void on_value(const jw_path_t *p, const char *v, int len, char type, void *vctx) {
    parse_ctx_t *ctx = vctx;
    p3d_status_t *s = &s_ps;
    char tmp[24];
    if (p->depth < 2) {
        if (p->depth == 1 && p->key[0] && !(p->klen[0] == 5 && !memcmp(p->key[0], "print", 5))) ctx->has_info = true;
        return;
    }
    if (!p->key[0] || p->klen[0] != 5 || memcmp(p->key[0], "print", 5)) { ctx->has_info = true; return; }
#define M(pat) jw_match(p, pat)
#define STR(dst) jw_copy(dst, sizeof(dst), v, len)
    if (p->depth == 2) {
        if (M("print.command")) STR(ctx->command);
        else if (M("print.gcode_state")) STR(s->state);
        else if (M("print.mc_percent")) s->pct = atoi(v);
        else if (M("print.mc_remaining_time")) s->remain = atoi(v);
        else if (M("print.layer_num")) s->layer = atoi(v);
        else if (M("print.total_layer_num")) s->layers = atoi(v);
        else if (M("print.nozzle_temper")) s->noz = atof(v);
        else if (M("print.nozzle_target_temper")) s->nozT = atof(v);
        else if (M("print.bed_temper")) s->bed = atof(v);
        else if (M("print.bed_target_temper")) s->bedT = atof(v);
        else if (M("print.chamber_temper")) s->cham = atof(v);
        else if (M("print.spd_lvl")) s->spd = atoi(v);
        else if (M("print.cooling_fan_speed")) s->fan_part = fan_pct(v);
        else if (M("print.big_fan1_speed")) s->fan_aux = fan_pct(v);
        else if (M("print.big_fan2_speed")) s->fan_cham = fan_pct(v);
        else if (M("print.subtask_name")) STR(s->task);
        else if (M("print.gcode_file")) STR(s->file);
        else if (M("print.print_error")) s->err = atoi(v);
        else if (M("print.wifi_signal")) s->wifi_dbm = atoi(v);
        else if (M("print.mc_print_stage")) s->stage = atoi(v);
        else if (M("print.stg_cur")) s->stg = atoi(v);
        else if (M("print.sdcard")) s->sd = v[0] == 't';
        else if (M("print.nozzle_diameter")) s->nozzle_diam = atof(v);
        else if (M("print.nozzle_type")) STR(s->nozzle_type);
        return;
    }
    if (M("print.device.ctc.info.temp")) { s->cham = atof(v); return; }
    if (M("print.hms.#.attr") || M("print.hms.#.code")) {
        int i = jw_index(p, 0);
        if (i + 1 > s->hms) s->hms = i + 1;
        if (i >= 0 && i < 6) {
            jw_copy(tmp, sizeof tmp, v, len);
            uint32_t val = (uint32_t)strtoul(tmp, NULL, 10);
            if (p->key[3][0] == 'a') s->hms_attr[i] = val; else s->hms_code[i] = val;
        }
        return;
    }
    if (M("print.lights_report.#.node") || M("print.lights_report.#.mode")) {
        int i = jw_index(p, 0);
        if (i >= 0 && i < 4) {
            if (p->key[3][0] == 'n') jw_copy(ctx->light_node[i], sizeof ctx->light_node[i], v, len);
            else jw_copy(ctx->light_mode[i], sizeof ctx->light_mode[i], v, len);
        }
        return;
    }
    if (M("print.ams.tray_now")) { s->tray_now = atoi(v); return; }
    if (M("print.ams.ams.#.humidity_raw")) {
        int a = jw_index(p, 0);
        if (a >= 0 && a < 4) s->ams_hum_raw[a] = atoi(v);
        return;
    }
    if (M("print.ams.ams.#.dry_time") || M("print.ams.ams.#.dry_setting.dry_temperature") ||
        M("print.ams.ams.#.dry_setting.dry_duration") || M("print.ams.ams.#.dry_setting.dry_filament")) {
        int a = jw_index(p, 0), last = p->depth - 1;
        if (a < 0 || a >= 4) return;
        if (key_is(p, last, "dry_time")) s->ams_dry_min[a] = atoi(v);
        else if (key_is(p, last, "dry_temperature")) s->ams_dry_temp[a] = atoi(v);
        else if (key_is(p, last, "dry_duration")) s->ams_dry_hours[a] = atoi(v);
        else if (key_is(p, last, "dry_filament")) STR(s->ams_dry_fil[a]);
        return;
    }
    if (M("print.ams.ams.#.humidity") || M("print.ams.ams.#.temp")) {
        int a = jw_index(p, 0);
        if (a >= 0 && a < 4) {
            if (p->key[4][0] == 'h') s->ams_hum[a] = atoi(v); else s->ams_temp[a] = atof(v);
            if (a + 1 > s->ams_count) s->ams_count = a + 1;
        }
        return;
    }
    if (p->depth == 7 && M("print.ams.ams.#.tray.#.id")) {
        int a = jw_index(p, 0), t = jw_index(p, 1);
        if (a >= 0 && a < 4 && t >= 0 && t < 4) {
            memset(&s->tray[a * 4 + t], 0, sizeof(p3d_tray_t));
            s->tray[a * 4 + t].remain = -1;
            if (a + 1 > s->ams_count) s->ams_count = a + 1;
        }
        return;
    }
    if (p->depth == 7 && (M("print.ams.ams.#.tray.#.tray_type") || M("print.ams.ams.#.tray.#.tray_color") ||
                          M("print.ams.ams.#.tray.#.remain") || M("print.ams.ams.#.tray.#.tray_info_idx") ||
                          M("print.ams.ams.#.tray.#.nozzle_temp_min") || M("print.ams.ams.#.tray.#.nozzle_temp_max"))) {
        int a = jw_index(p, 0), t = jw_index(p, 1);
        if (a < 0 || a >= 4 || t < 0 || t >= 4) return;
        p3d_tray_t *tr = &s->tray[a * 4 + t];
        if (key_is(p, 6, "remain")) tr->remain = atoi(v);
        else if (key_is(p, 6, "tray_type")) { STR(tr->type); tr->present = tr->type[0] != 0; }
        else if (key_is(p, 6, "tray_color")) STR(tr->color);
        else if (key_is(p, 6, "tray_info_idx")) STR(tr->idx);
        else if (key_is(p, 6, "nozzle_temp_min")) tr->tmin = atoi(v);
        else if (key_is(p, 6, "nozzle_temp_max")) tr->tmax = atoi(v);
        return;
    }
    if (M("print.vt_tray.tray_type")) { STR(s->vt.type); s->vt.present = s->vt.type[0] != 0; return; }
    if (M("print.vt_tray.tray_color")) { STR(s->vt.color); return; }
#undef M
#undef STR
}

static void handle_message(const char *data, int len) {
    static p3d_status_t before;
    parse_ctx_t ctx = {0};
    LOCK();
    memcpy(&before, &s_ps, sizeof before);
    if (memmem(data, len, "\"hms\":[", 7)) {
        s_ps.hms = 0;
        memset(s_ps.hms_attr, 0, sizeof s_ps.hms_attr);
        memset(s_ps.hms_code, 0, sizeof s_ps.hms_code);
    }
    int r = jw_parse(data, len, on_value, &ctx);
    for (int i = 0; i < 4; i++)
        if (!strcmp(ctx.light_node[i], "chamber_light") && ctx.light_mode[i][0]) s_ps.light = strcmp(ctx.light_mode[i], "off") != 0;
    s_ps.last_ms = (uint32_t)now_ms();
    s_ps.have_data = true;
    if (memcmp(before.state, s_ps.state, sizeof s_ps - offsetof(p3d_status_t, state))) s_ps.seq++;
    UNLOCK();
    if (r) ESP_LOGW(TAG, "json parse error (len %d)", len);
    // command replies, info and errors go to the server log, like the original bridge
    if (ctx.has_info || (ctx.command[0] && strcmp(ctx.command, "push_status"))) cloud_forward(data, len);
}

/* ---------------- MQTT ---------------- */
static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_mqtt_event_handle_t e = data;
    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "printer connected");
            LOCK(); s_ps.connected = true; s_ps.seq++; UNLOCK();
            esp_mqtt_client_subscribe(e->client, s_topic_report, 0);
            esp_mqtt_client_publish(e->client, s_topic_req,
                                    "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\",\"version\":1,\"push_target\":1}}", 0, 0, 0);
            break;
        case MQTT_EVENT_DISCONNECTED:
            if (s_ps.connected) ESP_LOGW(TAG, "printer disconnected");
            LOCK(); s_ps.connected = false; s_ps.seq++; UNLOCK();
            break;
        case MQTT_EVENT_DATA:
            if (e->current_data_offset == 0) {
                free(s_rx);
                s_rx = NULL;
                s_rx_len = 0;
                if (e->total_data_len > MAX_MSG) { ESP_LOGW(TAG, "msg too big %d", e->total_data_len); break; }
                if (e->data_len == e->total_data_len) { handle_message(e->data, e->data_len); break; }
                s_rx = malloc(e->total_data_len + 1);
                if (!s_rx) { ESP_LOGW(TAG, "no mem for %d", e->total_data_len); break; }
            }
            if (!s_rx) break;
            memcpy(s_rx + e->current_data_offset, e->data, e->data_len);
            s_rx_len = e->current_data_offset + e->data_len;
            if (s_rx_len >= e->total_data_len) {
                handle_message(s_rx, s_rx_len);
                free(s_rx);
                s_rx = NULL;
            }
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGW(TAG, "MQTT error");
            break;
        default:
            break;
    }
}

// (re)create the MQTT client from the current config; caller holds s_mqtt_lock
static void mqtt_restart_locked(void) {
    if (s_mqtt) {
        esp_mqtt_client_destroy(s_mqtt);
        s_mqtt = NULL;
        free(s_rx);
        s_rx = NULL;
    }
    LOCK();
    memset(&s_ps, 0, sizeof s_ps);
    s_ps.seq = 1;
    bool ok = s_cfg.ip[0] && s_cfg.serial[0] && s_cfg.code[0];
    snprintf(s_topic_report, sizeof s_topic_report, "device/%s/report", s_cfg.serial);
    snprintf(s_topic_req, sizeof s_topic_req, "device/%s/request", s_cfg.serial);
    snprintf(s_uri, sizeof s_uri, "mqtts://%s:8883", s_cfg.ip);
    strcpy(s_code, s_cfg.code);
    UNLOCK();
    if (!ok) return;
    esp_mqtt_client_config_t c = {
        .broker.address.uri = s_uri,
        // the printer uses a self-signed certificate on the LAN; no CA is configured for this link only
        .broker.verification.skip_cert_common_name_check = true,
        .credentials.username = "bblp",
        .credentials.client_id = s_cid,
        .credentials.authentication.password = s_code,
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 5000,
        .network.timeout_ms = 15000,
        .buffer.size = 8192,   // a full P2S report (~7.5 KB) fits without reassembly
        .buffer.out_size = 2048,
        .task.stack_size = 6144,
    };
    s_mqtt = esp_mqtt_client_init(&c);
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    esp_mqtt_client_start(s_mqtt);
    ESP_LOGI(TAG, "connecting to printer %s (%s)", s_uri, s_topic_report);
}

static void mqtt_restart(void) {
    xSemaphoreTake(s_mqtt_lock, portMAX_DELAY);
    mqtt_restart_locked();
    xSemaphoreGive(s_mqtt_lock);
}

bool p3d_publish(const char *json) {
    bool ok = false;
    xSemaphoreTake(s_mqtt_lock, portMAX_DELAY);
    if (s_mqtt && s_ps.connected) ok = esp_mqtt_client_publish(s_mqtt, s_topic_req, json, 0, 0, 0) >= 0;
    xSemaphoreGive(s_mqtt_lock);
    return ok;
}

bool p3d_cmd(const char *action, int arg) {
    char b[320];
    uint32_t q = s_seq_id++;
    if (!strcmp(action, "light"))
        snprintf(b, sizeof b, "{\"system\":{\"sequence_id\":\"%lu\",\"command\":\"ledctrl\",\"led_node\":\"chamber_light\","
                              "\"led_mode\":\"%s\",\"led_on_time\":500,\"led_off_time\":500,\"loop_times\":0,\"interval_time\":0}}",
                 (unsigned long)q, arg ? "on" : "off");
    else if (!strcmp(action, "speed"))
        snprintf(b, sizeof b, "{\"print\":{\"sequence_id\":\"%lu\",\"command\":\"print_speed\",\"param\":\"%d\"}}",
                 (unsigned long)q, arg < 1 ? 1 : arg > 4 ? 4 : arg);
    else
        snprintf(b, sizeof b, "{\"print\":{\"sequence_id\":\"%lu\",\"command\":\"%s\",\"param\":\"\"}}", (unsigned long)q, action);
    bool ok = p3d_publish(b);
    p3d_msg(ok ? "Đã gửi lệnh tới máy in" : "Máy in chưa kết nối");
    if (ok) {   // ask for a fresh report so the screen follows quickly
        snprintf(b, sizeof b, "{\"pushing\":{\"sequence_id\":\"%lu\",\"command\":\"pushall\"}}", (unsigned long)s_seq_id++);
        p3d_publish(b);
    }
    return ok;
}

static void pushall_task(void *arg) {
    for (;;) {   // full report every 5 min, like the original bridge
        vTaskDelay(pdMS_TO_TICKS(300000));
        char b[96];
        snprintf(b, sizeof b, "{\"pushing\":{\"sequence_id\":\"%lu\",\"command\":\"pushall\"}}", (unsigned long)s_seq_id++);
        p3d_publish(b);
    }
}

/* ---------------- SSDP discovery: printers announce themselves on UDP 2021 ---------------- */
static void header(const char *msg, const char *name, char *out, size_t cap) {
    out[0] = 0;
    const char *p = strcasestr(msg, name);
    if (!p) return;
    p += strlen(name);
    while (*p == ' ' || *p == ':') p++;
    size_t n = strcspn(p, "\r\n");
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
}

static void ssdp_task(void *arg) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(2021), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) { ESP_LOGW(TAG, "ssdp bind failed"); vTaskDelete(NULL); }
    char *buf = malloc(768);
    while (buf) {
        int n = recv(s, buf, 767, 0);
        if (n <= 0) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        buf[n] = 0;
        if (!strcasestr(buf, "bambulab")) continue;
        p3d_found_t f = {.seen_ms = now_ms()};
        header(buf, "\nLocation", f.ip, sizeof f.ip);
        header(buf, "\nUSN", f.serial, sizeof f.serial);
        header(buf, "\nDevName.bambu.com", f.name, sizeof f.name);
        header(buf, "\nDevModel.bambu.com", f.model, sizeof f.model);
        if (!f.ip[0] || !f.serial[0]) continue;
        LOCK();
        int slot = NFOUND - 1;
        for (int i = 0; i < NFOUND; i++)
            if (!strcmp(s_found[i].serial, f.serial) || !s_found[i].serial[0]) { slot = i; break; }
        bool fresh = strcmp(s_found[slot].serial, f.serial) != 0;
        s_found[slot] = f;
        // the printer may have a new DHCP address: follow it
        bool moved = !strcmp(s_cfg.serial, f.serial) && strcmp(s_cfg.ip, f.ip);
        if (moved) { snprintf(s_cfg.ip, sizeof s_cfg.ip, "%s", f.ip); cfg_save(); }
        UNLOCK();
        if (fresh) ESP_LOGI(TAG, "found printer %s %s at %s", f.name, f.serial, f.ip);
        if (moved) { ESP_LOGI(TAG, "printer moved to %s", f.ip); mqtt_restart(); }
    }
    vTaskDelete(NULL);
}

/* ---------------- public API ---------------- */
void p3d_init(void) {
    s_lock = xSemaphoreCreateMutex();
    s_mqtt_lock = xSemaphoreCreateMutex();
    cfg_load();
}

void p3d_start(void) {
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_cid, sizeof s_cid, "zenixclock-%02x%02x%02x", mac[3], mac[4], mac[5]);
    mqtt_restart();   // the MQTT client waits for Wi-Fi on its own
    xTaskCreate(pushall_task, "pushall", 2560, NULL, 3, NULL);
    xTaskCreate(ssdp_task, "ssdp", 3072, NULL, 3, NULL);
    cloud_start();
}

bool p3d_configured(void) {
    LOCK();
    bool ok = s_cfg.ip[0] && s_cfg.serial[0] && s_cfg.code[0];
    UNLOCK();
    return ok;
}

p3d_cfg_t p3d_get_cfg(void) {
    LOCK();
    p3d_cfg_t c = s_cfg;
    UNLOCK();
    return c;
}

void p3d_set_printer(const char *ip, const char *serial, const char *code) {
    LOCK();
    if (ip) snprintf(s_cfg.ip, sizeof s_cfg.ip, "%s", ip);
    if (serial) snprintf(s_cfg.serial, sizeof s_cfg.serial, "%s", serial);
    if (code) snprintf(s_cfg.code, sizeof s_cfg.code, "%s", code);
    cfg_save();
    UNLOCK();
    mqtt_restart();
    cloud_restart();   // hello carries the serial and printer IP
}

void p3d_set_show(uint16_t show) {
    LOCK();
    s_cfg.show = show;
    cfg_save();
    UNLOCK();
}

void p3d_forget(void) {
    LOCK();
    s_cfg.ip[0] = s_cfg.serial[0] = s_cfg.code[0] = 0;
    cfg_save();
    UNLOCK();
    mqtt_restart();
    cloud_restart();
}

void p3d_status(p3d_status_t *out) {
    LOCK();
    *out = s_ps;
    UNLOCK();
}

bool p3d_printing(const p3d_status_t *s) {
    return s->connected && s->have_data &&
           (!strcmp(s->state, "RUNNING") || !strcmp(s->state, "PAUSE") || !strcmp(s->state, "PREPARE"));
}

const char *p3d_state_text(const p3d_status_t *s, uint32_t *color) {
    uint32_t c = 0x94A3B8;
    const char *t;
    if (!p3d_configured()) t = "Chưa kết nối";
    else if (!s->connected) { t = "Đang kết nối máy in"; c = 0xFBBF24; }
    else if (!s->have_data) t = "Đang đọc dữ liệu";
    else if (!strcmp(s->state, "RUNNING")) { t = "Đang in"; c = 0x4ADE80; }
    else if (!strcmp(s->state, "PAUSE")) { t = "Tạm dừng"; c = 0xFBBF24; }
    else if (!strcmp(s->state, "PREPARE")) { t = "Chuẩn bị"; c = 0x38BDF8; }
    else if (!strcmp(s->state, "FINISH")) { t = "In xong"; c = 0x4ADE80; }
    else if (!strcmp(s->state, "FAILED")) { t = "In lỗi"; c = 0xF87171; }
    else t = "Đang rảnh";
    if (color) *color = c;
    return t;
}

int p3d_found(p3d_found_t *out, int max) {
    int n = 0;
    int64_t now = now_ms();
    LOCK();
    for (int i = 0; i < NFOUND && n < max; i++)
        if (s_found[i].serial[0] && now - s_found[i].seen_ms < 120000) out[n++] = s_found[i];
    UNLOCK();
    return n;
}

void p3d_msg(const char *m) {
    LOCK();
    snprintf(s_msg, sizeof s_msg, "%s", m);
    s_msg_ms = now_ms();
    UNLOCK();
}

bool p3d_get_msg(char *out, size_t n) {
    LOCK();
    bool on = s_msg[0] && now_ms() - s_msg_ms < 3000;
    if (on) snprintf(out, n, "%s", s_msg);
    UNLOCK();
    return on;
}

/* ---------------- status in the bridge protocol format ---------------- */
static void json_str(char *b, size_t n, size_t *pos, const char *s) {
    if (*pos + 2 >= n) return;
    b[(*pos)++] = '"';
    for (; *s && *pos + 7 < n; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') { b[(*pos)++] = '\\'; b[(*pos)++] = c; }
        else if (c < 0x20) *pos += snprintf(b + *pos, n - *pos, "\\u%04x", c);
        else b[(*pos)++] = c;
    }
    b[(*pos)++] = '"';
    b[*pos] = 0;
}

static void add_tray(char *b, size_t n, size_t *pos, const p3d_tray_t *t) {
    *pos += snprintf(b + *pos, n - *pos, "{\"p\":%d,\"t\":", t->present);
    json_str(b, n, pos, t->type);
    *pos += snprintf(b + *pos, n - *pos, ",\"c\":");
    json_str(b, n, pos, t->color);
    *pos += snprintf(b + *pos, n - *pos, ",\"r\":%d,\"ix\":", t->remain);
    json_str(b, n, pos, t->idx);
    *pos += snprintf(b + *pos, n - *pos, ",\"n0\":%d,\"n1\":%d}", t->tmin, t->tmax);
}

int p3d_status_json(char *b, size_t n) {
    size_t pos = 0;
    LOCK();
    p3d_status_t *s = &s_ps;
    pos += snprintf(b + pos, n - pos, "{\"online\":%d,\"paused\":0,\"have\":%d,\"age\":%lu,\"state\":", s->connected,
                    s->have_data, (unsigned long)((uint32_t)now_ms() - s->last_ms));
    json_str(b, n, &pos, s->state);
    pos += snprintf(b + pos, n - pos,
                    ",\"pct\":%d,\"remain\":%d,\"layer\":%d,\"layers\":%d,"
                    "\"noz\":%.1f,\"nozT\":%.0f,\"bed\":%.1f,\"bedT\":%.0f,\"cham\":%.0f,"
                    "\"spd\":%d,\"fan\":[%d,%d,%d],\"err\":%d,\"hms\":%d,\"wifi\":%d,"
                    "\"stage\":%d,\"stg\":%d,\"light\":%d,\"sd\":%d,\"trayNow\":%d,\"nd\":%.1f,\"task\":",
                    s->pct, s->remain, s->layer, s->layers, s->noz, s->nozT, s->bed, s->bedT, s->cham, s->spd, s->fan_part,
                    s->fan_aux, s->fan_cham, s->err, s->hms, s->wifi_dbm, s->stage, s->stg, s->light, s->sd, s->tray_now,
                    s->nozzle_diam);
    json_str(b, n, &pos, s->task);
    pos += snprintf(b + pos, n - pos, ",\"file\":");
    json_str(b, n, &pos, s->file);
    pos += snprintf(b + pos, n - pos, ",\"ams\":[");
    for (int a = 0; a < s->ams_count && a < 4; a++) {
        pos += snprintf(b + pos, n - pos, "%s{\"h\":%d,\"hr\":%d,\"tp\":%.1f,\"dt\":%d,\"dT\":%d,\"dh\":%d,\"df\":", a ? "," : "",
                        s->ams_hum[a], s->ams_hum_raw[a], s->ams_temp[a], s->ams_dry_min[a], s->ams_dry_temp[a], s->ams_dry_hours[a]);
        json_str(b, n, &pos, s->ams_dry_fil[a]);
        pos += snprintf(b + pos, n - pos, ",\"tr\":[");
        for (int t = 0; t < 4; t++) {
            if (t) pos += snprintf(b + pos, n - pos, ",");
            add_tray(b, n, &pos, &s->tray[a * 4 + t]);
        }
        pos += snprintf(b + pos, n - pos, "]}");
    }
    pos += snprintf(b + pos, n - pos, "],\"hmsl\":[");
    for (int i = 0; i < s->hms && i < 6; i++)
        pos += snprintf(b + pos, n - pos, "%s[\"%08lX\",\"%08lX\"]", i ? "," : "", (unsigned long)s->hms_attr[i],
                        (unsigned long)s->hms_code[i]);
    pos += snprintf(b + pos, n - pos, "],\"vt\":");
    add_tray(b, n, &pos, &s->vt);
    pos += snprintf(b + pos, n - pos, "}");
    UNLOCK();
    return pos < n ? (int)pos : -1;
}

/* ---------------- settings page (http://<clock-ip>/) ---------------- */
static void html_attr(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 7 < cap; in++) {
        const char *r = *in == '&' ? "&amp;" : *in == '<' ? "&lt;" : *in == '"' ? "&quot;" : *in == '\'' ? "&#39;" : NULL;
        if (r) { size_t n = strlen(r); memcpy(out + o, r, n); o += n; }
        else out[o++] = *in;
    }
    out[o] = 0;
}

static const char PAGE_HEAD[] =
    "<!doctype html><html lang='vi'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'><title>Zenix Clock</title><style>"
    "*{box-sizing:border-box}body{font-family:system-ui,sans-serif;background:#0b1020;color:#e5e9f0;margin:0}"
    "main{max-width:440px;margin:0 auto;padding:24px 16px 40px}h1{font-size:22px;margin:0 0 4px}"
    "h2{font-size:15px;color:#c7ced9;margin:22px 0 8px}.sub{color:#8a94a6;margin:0 0 14px;font-size:14px}"
    ".box{background:#111a2e;border:1px solid #1e293b;border-radius:14px;padding:14px 16px}"
    "label{display:block;font-size:14px;margin:10px 0 6px;color:#c7ced9}"
    "input{width:100%;padding:12px;border-radius:10px;border:1px solid #26314a;background:#0b1020;color:#e5e9f0;font-size:16px}"
    "button{margin-top:18px;width:100%;padding:13px;border:0;border-radius:10px;background:#38bdf8;color:#04121f;"
    "font-size:16px;font-weight:600}.f{display:block;width:100%;margin:0 0 8px;padding:12px;border-radius:10px;"
    "border:1px solid #26314a;background:#16233d;color:#e5e9f0;text-align:left;font-size:15px}.f small{color:#8a94a6}"
    ".st{font-size:14px;line-height:1.7}.st b{color:#e5e9f0}.hint{font-size:13px;color:#8a94a6;margin-top:6px}"
    "</style></head><body><main><h1>Zenix Clock</h1><p class='sub'>Bridge máy in 3D Bambu Lab (chế độ LAN / Developer)</p>";

static esp_err_t page_get(httpd_req_t *req) {
    p3d_cfg_t c = p3d_get_cfg();
    p3d_status_t *st = malloc(sizeof *st);
    char *b = malloc(1400), e1[120], e2[64], e3[200];
    if (!b || !st) { free(b); free(st); return httpd_resp_send_500(req); }
    p3d_status(st);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send_chunk(req, PAGE_HEAD, HTTPD_RESP_USE_STRLEN);
    cloud_link_t cl = cloud_link();
    snprintf(b, 1400, "<div class='box st'>Máy in: <b>%s</b><br>Server: <b>%s</b></div>", p3d_state_text(st, NULL),
             cl == CLOUD_ONLINE ? "Đã kết nối" : cl == CLOUD_CONNECTING ? "Đang kết nối" : "Chưa cài đặt");
    httpd_resp_send_chunk(req, b, HTTPD_RESP_USE_STRLEN);
    p3d_found_t f[NFOUND];
    int nf = p3d_found(f, NFOUND);
    if (nf) {
        httpd_resp_send_chunk(req, "<h2>Máy in tìm thấy trong mạng</h2>", HTTPD_RESP_USE_STRLEN);
        for (int i = 0; i < nf; i++) {
            html_attr(f[i].name, e1, sizeof e1);
            snprintf(b, 1400, "<button type='button' class='f' onclick=\"pick('%s','%s')\">%s <small>%s · %s</small></button>",
                     f[i].ip, f[i].serial, e1[0] ? e1 : "Bambu Lab", f[i].ip, f[i].serial);
            httpd_resp_send_chunk(req, b, HTTPD_RESP_USE_STRLEN);
        }
    }
    html_attr(c.ip, e1, sizeof e1);
    html_attr(c.serial, e2, sizeof e2);
    snprintf(b, 1400,
             "<form method='post' action='/p3d'><h2>Máy in</h2><div class='box'>"
             "<label>Địa chỉ IP</label><input name='ip' id='ip' value='%s' inputmode='decimal'>"
             "<label>Số serial</label><input name='sn' id='sn' value='%s' autocapitalize='characters'>"
             "<label>Access Code</label><input name='code' type='password' placeholder='%s' autocomplete='off'>"
             "<div class='hint'>Trên máy in: Cài đặt › WLAN/LAN Only, bật Developer mode, xem Access Code.</div></div>",
             e1, e2, c.code[0] ? "Đã lưu, để trống nếu giữ nguyên" : "8 ký tự trên màn hình máy in");
    httpd_resp_send_chunk(req, b, HTTPD_RESP_USE_STRLEN);
    html_attr(c.server, e3, sizeof e3);
    snprintf(b, 1400,
             "<h2>Server</h2><div class='box'><label>Địa chỉ WebSocket</label><input name='srv' value='%s'>"
             "<label>DEVICE_TOKEN</label><input name='tok' type='password' placeholder='%s' autocomplete='off'>"
             "<div class='hint'>Server chỉ nhận một bridge: khi đồng hồ kết nối, bridge cũ sẽ bị ngắt.</div></div>"
             "<button type='submit'>Lưu</button></form>"
             "<script>function pick(i,s){ip.value=i;sn.value=s;document.querySelector('[name=code]').focus()}</script>"
             "</main></body></html>",
             e3, c.token[0] ? "Đã lưu, để trống nếu giữ nguyên" : "Lấy trong file .env của server");
    httpd_resp_send_chunk(req, b, HTTPD_RESP_USE_STRLEN);
    free(b);
    free(st);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && s[1] && s[2]) { char h[3] = {s[1], s[2], 0}; *o++ = (char)strtol(h, NULL, 16); s += 2; }
        else *o++ = *s;
    }
    *o = 0;
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    char *p = s;
    while (*p == ' ') p++;
    memmove(s, p, strlen(p) + 1);
}

static esp_err_t save_post(httpd_req_t *req) {
    char *body = calloc(1, 1024);
    char ip[120] = "", sn[80] = "", code[64] = "", srv[400] = "", tok[220] = "";
    if (!body) return httpd_resp_send_500(req);
    int len = httpd_req_recv(req, body, 1023);
    if (len <= 0) { free(body); return ESP_FAIL; }
    body[len] = 0;
    httpd_query_key_value(body, "ip", ip, sizeof ip);
    httpd_query_key_value(body, "sn", sn, sizeof sn);
    httpd_query_key_value(body, "code", code, sizeof code);
    httpd_query_key_value(body, "srv", srv, sizeof srv);
    httpd_query_key_value(body, "tok", tok, sizeof tok);
    free(body);
    char *f[] = {ip, sn, code, srv, tok};
    for (int i = 0; i < 5; i++) { url_decode(f[i]); trim(f[i]); }
    LOCK();
    snprintf(s_cfg.ip, sizeof s_cfg.ip, "%s", ip);
    snprintf(s_cfg.serial, sizeof s_cfg.serial, "%s", sn);
    if (code[0]) snprintf(s_cfg.code, sizeof s_cfg.code, "%s", code);
    if (!strncmp(srv, "wss://", 6) || !strncmp(srv, "ws://", 5)) snprintf(s_cfg.server, sizeof s_cfg.server, "%s", srv);
    if (tok[0]) snprintf(s_cfg.token, sizeof s_cfg.token, "%s", tok);
    cfg_save();
    UNLOCK();
    mqtt_restart();
    cloud_restart();
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

void p3d_register_http(httpd_handle_t h) {
    httpd_uri_t a = {.uri = "/", .method = HTTP_GET, .handler = page_get};
    httpd_uri_t b = {.uri = "/p3d", .method = HTTP_POST, .handler = save_post};
    httpd_register_uri_handler(h, &a);
    httpd_register_uri_handler(h, &b);
}
