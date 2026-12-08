// WebSocket link to the P2S Bridge server, same protocol as the original bridge firmware.
//   up:   {"t":"hello"} {"t":"status","p":{...}} {"t":"ack"} {"t":"mqtt_msg"}
//   down: {"t":"mqtt","id","payload"} {"t":"status_req"} {"t":"alert"} {"t":"toast"} {"t":"reboot"} ...
// File transfer (put/ls/rm/get), camera snapshots and OTA are not available on the clock: those requests
// are answered with an error so the web app shows a clear message instead of waiting.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "json_walk.h"

static const char *TAG = "cloud";
p3d_alert_t g_p3d_alert;
static esp_websocket_client_handle_t s_ws;
static volatile bool s_online;
static volatile bool s_restart;
static char *s_txt;
static int s_txt_cap;
static char s_uri[128], s_headers[200];

static uint32_t ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static bool send_text(const char *s, int timeout_ms) {
    if (!s_ws || !s_online) return false;
    return esp_websocket_client_send_text(s_ws, s, strlen(s), pdMS_TO_TICKS(timeout_ms)) >= 0;
}

static void esc(char *out, size_t cap, const char *in) {
    size_t o = 0;
    for (; *in && o + 3 < cap; in++) {
        if (*in == '"' || *in == '\\') out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

static void ack(const char *id, bool ok, const char *err) {
    char b[200], e1[48], e2[100];
    esc(e1, sizeof e1, id);
    esc(e2, sizeof e2, err);
    snprintf(b, sizeof b, "{\"t\":\"ack\",\"id\":\"%s\",\"ok\":%s,\"err\":\"%s\"}", e1, ok ? "true" : "false", e2);
    send_text(b, 2000);
}

static void send_hello(void) {
    p3d_cfg_t c = p3d_get_cfg();
    app_state_t st;
    state_lock(); st = g_state; state_unlock();
    char b[360], sn[48], pip[80];
    esc(sn, sizeof sn, c.serial);
    esc(pip, sizeof pip, c.ip);
    snprintf(b, sizeof b,
             "{\"t\":\"hello\",\"fw\":\"zenix-clock-" FW_VERSION "\",\"sn\":\"%s\",\"pip\":\"%s\",\"ip\":\"%s\",\"heap\":%u,"
             "\"minheap\":%u,\"reset\":%d}",
             sn, pip, st.ip, (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(), (int)esp_reset_reason());
    send_text(b, 2000);
}

void cloud_forward(const char *data, int len) {
    if (!s_online || len > 3500) return;
    char *b = malloc(len + 40);
    if (!b) return;
    snprintf(b, len + 40, "{\"t\":\"mqtt_msg\",\"data\":%.*s}", len, data);
    send_text(b, 1000);
    free(b);
}

/* ---------------- incoming commands ---------------- */
typedef struct { char t[16], id[40], title[48], text[160], msg[64]; int level; } cmd_fields_t;

static void on_field(const jw_path_t *p, const char *v, int len, char type, void *ctx) {
    cmd_fields_t *f = ctx;
    if (p->depth != 1 || !p->key[0]) return;
#define K(name) (p->klen[0] == (short)strlen(name) && !memcmp(p->key[0], name, strlen(name)))
    if (K("t")) jw_copy(f->t, sizeof f->t, v, len);
    else if (K("id")) jw_copy(f->id, sizeof f->id, v, len);
    else if (K("title")) jw_copy(f->title, sizeof f->title, v, len);
    else if (K("text")) jw_copy(f->text, sizeof f->text, v, len);
    else if (K("msg")) jw_copy(f->msg, sizeof f->msg, v, len);
    else if (K("level")) f->level = atoi(v);
#undef K
}

// raw text of the top-level "payload" object (braces matched, strings skipped)
static bool payload_span(char *s, char **start, int *len) {
    char *p = strstr(s, "\"payload\":");
    if (!p) return false;
    p += 10;
    while (*p == ' ') p++;
    if (*p != '{') return false;
    int depth = 0;
    bool str = false;
    for (char *q = p; *q; q++) {
        if (str) { if (*q == '\\' && q[1]) q++; else if (*q == '"') str = false; continue; }
        if (*q == '"') str = true;
        else if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) { *start = p; *len = q - p + 1; return true; }
    }
    return false;
}

static void handle_command(char *json, int len) {
    cmd_fields_t *f = calloc(1, sizeof *f);
    if (!f) return;
    jw_parse(json, len, on_field, f);
    const char *t = f->t;
    if (!strcmp(t, "mqtt")) {
        char *ps;
        int pl;
        bool ok = false;
        if (payload_span(json, &ps, &pl)) {
            char keep = ps[pl];
            ps[pl] = 0;
            ok = p3d_publish(ps);
            ps[pl] = keep;
        }
        ack(f->id, ok, ok ? "" : "máy in chưa kết nối MQTT");
        if (ok) p3d_msg("Lệnh từ server đã gửi tới máy in");
    } else if (!strcmp(t, "status_req")) {
        p3d_publish("{\"pushing\":{\"sequence_id\":\"1\",\"command\":\"pushall\"}}");
    } else if (!strcmp(t, "alert")) {
        snprintf(g_p3d_alert.title, sizeof g_p3d_alert.title, "%s", f->title);
        snprintf(g_p3d_alert.text, sizeof g_p3d_alert.text, "%s", f->text);
        g_p3d_alert.level = f->title[0] || f->text[0] ? f->level : 0;
        g_p3d_alert.ms = esp_timer_get_time() / 1000;
    } else if (!strcmp(t, "toast")) {
        if (f->msg[0]) p3d_msg(f->msg);
    } else if (!strcmp(t, "cancel")) {
        ack(f->id, true, "");
    } else if (!strcmp(t, "reboot")) {
        ack(f->id, true, "");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    } else if (!strcmp(t, "put") || !strcmp(t, "ls") || !strcmp(t, "rm") || !strcmp(t, "get") || !strcmp(t, "snap") ||
               !strcmp(t, "ota")) {
        ack(f->id, false, "Zenix Clock chưa hỗ trợ chép file, ảnh camera và cập nhật OTA");
    }
    free(f);
}

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    esp_websocket_event_data_t *e = data;
    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "connected to server");
            s_online = true;
            send_hello();
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            if (s_online) ESP_LOGW(TAG, "disconnected");
            s_online = false;
            break;
        case WEBSOCKET_EVENT_DATA:
            if (e->op_code == 0x1 || (e->op_code == 0x0 && s_txt)) {   // text (binary frames are file data: ignored)
                int total = e->payload_len;
                if (total <= 0 || total > 8192) break;
                if (e->payload_offset == 0 && s_txt_cap < total + 1) {
                    free(s_txt);
                    s_txt = malloc(total + 1);
                    s_txt_cap = s_txt ? total + 1 : 0;
                }
                if (!s_txt || e->payload_offset + e->data_len > total) break;
                memcpy(s_txt + e->payload_offset, e->data_ptr, e->data_len);
                if (e->payload_offset + e->data_len == total) {
                    s_txt[total] = 0;
                    handle_command(s_txt, total);
                    if (s_txt_cap > 1024) { free(s_txt); s_txt = NULL; s_txt_cap = 0; }
                }
            }
            break;
        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGW(TAG, "websocket error");
            break;
        default:
            break;
    }
}

static void ws_stop(void) {
    if (!s_ws) return;
    esp_websocket_client_stop(s_ws);
    esp_websocket_client_destroy(s_ws);
    s_ws = NULL;
    s_online = false;
}

static void ws_begin(void) {
    p3d_cfg_t c = p3d_get_cfg();
    if (!c.token[0] || !c.server[0]) { ESP_LOGI(TAG, "no DEVICE_TOKEN: server link off"); return; }
    snprintf(s_uri, sizeof s_uri, "%s", c.server);
    snprintf(s_headers, sizeof s_headers, "Authorization: Bearer %s\r\nX-Printer: %s\r\n", c.token, c.serial);
    esp_websocket_client_config_t cfg = {
        .uri = s_uri,
        .headers = s_headers,
        .buffer_size = 2048,
        .task_stack = 6144,
        .reconnect_timeout_ms = 5000,
        .network_timeout_ms = 20000,
        .ping_interval_sec = 20,
        .pingpong_timeout_sec = 90,
        .keep_alive_enable = true,
    };
    if (!strncmp(s_uri, "wss://", 6)) cfg.crt_bundle_attach = esp_crt_bundle_attach;
    s_ws = esp_websocket_client_init(&cfg);
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    esp_websocket_client_start(s_ws);
    ESP_LOGI(TAG, "connecting to %s", s_uri);
}

// Owns the link: starts it once Wi-Fi is up and the printer had a chance to connect first (two TLS
// handshakes at once are hard on the C3's RAM), restarts it on settings changes, sends status.
static void cloud_task(void *arg) {
    uint32_t last_seq = 0, last_sent = 0, last_hello = 0, up_since = 0;
    char *buf = malloc(2400);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        state_lock();
        bool wifi = g_state.wifi == WIFI_ST_CONNECTED;
        state_unlock();
        if (!wifi) { up_since = 0; continue; }
        if (!up_since) up_since = ms();
        if (s_restart) { s_restart = false; ws_stop(); }
        if (!s_ws) {
            p3d_status_t *ps = malloc(sizeof *ps);
            bool printer_ready = true;
            if (ps) { p3d_status(ps); printer_ready = ps->connected || !p3d_configured(); free(ps); }
            if (printer_ready || ms() - up_since > 20000) ws_begin();
            if (!s_ws) { vTaskDelay(pdMS_TO_TICKS(4000)); continue; }
        }
        if (!s_online || !buf) continue;
        static p3d_status_t ps;
        p3d_status(&ps);
        uint32_t now = ms();
        // on change (at most every 2 s) or every 30 s as a heartbeat
        if ((ps.seq != last_seq && now - last_sent >= 2000) || now - last_sent >= 30000) {
            last_seq = ps.seq;
            strcpy(buf, "{\"t\":\"status\",\"p\":");
            int n = p3d_status_json(buf + 18, 2400 - 60);
            if (n > 0) {
                state_lock(); int rssi = g_state.rssi; state_unlock();
                snprintf(buf + 18 + n, 2400 - 18 - n, ",\"rssi\":%d,\"heap\":%u}", rssi, (unsigned)esp_get_free_heap_size());
                if (send_text(buf, 2000)) last_sent = now;
            } else ESP_LOGW(TAG, "status too large");
        }
        if (now - last_hello > 300000) { last_hello = now; send_hello(); }
    }
}

void cloud_start(void) { xTaskCreate(cloud_task, "cloud", 4096, NULL, 4, NULL); }
void cloud_restart(void) { s_restart = true; }

cloud_link_t cloud_link(void) {
    if (s_online) return CLOUD_ONLINE;
    p3d_cfg_t c = p3d_get_cfg();
    return c.token[0] ? CLOUD_CONNECTING : CLOUD_OFF;
}
