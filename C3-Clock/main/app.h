#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_lcd_panel_ops.h"

#define SCR_W 320
#define SCR_H 240
#define FW_VERSION "1.4.0"

typedef enum { WIFI_ST_CONNECTING, WIFI_ST_CONNECTED, WIFI_ST_PORTAL } wifi_state_t;

typedef struct { int64_t t; float temp; int code; int pop; } wx_hour_t;
typedef struct { int64_t t; int code; float tmax, tmin; int pop; float uv; } wx_day_t;

typedef struct {
    wifi_state_t wifi;
    int rssi;
    char ssid[33];
    char ip[16];
    bool time_synced;
    // current weather
    bool wx_valid;
    float temp, feels, wind, uv;
    int humidity, code;
    bool is_day;
    float tmax, tmin;
    int64_t sunrise, sunset;
    // air quality
    bool aq_valid;
    int aqi;
    float pm25;
    // forecasts
    wx_hour_t hours[8];   // every 3 h over the next 24 h
    int nhours;
    wx_day_t days[7];
    int ndays;
    int64_t wx_updated;   // unix time of last successful fetch
    char city[40];
} app_state_t;

extern app_state_t g_state;
void state_lock(void);
void state_unlock(void);

/* settings.c */
typedef struct { uint8_t h12, auto_home, rot; } settings_t;
extern settings_t g_cfg;
void settings_load(void);
void settings_save(void);
int settings_auto_home_s(void);          // 0 = never
const char *settings_auto_home_text(void);

/* lcd.c */
esp_lcd_panel_handle_t lcd_start(void);
void lcd_set_rotation(int rot);
void lcd_set_flush_done_cb(void (*cb)(void));
void lcd_reinit(int rot);

/* led_ring.c */
#define LED_COUNT 45
enum { LED_CLOCK, LED_RAINBOW, LED_BREATH, LED_SOLID, LED_COMET, LED_NIGHT, LED_CANDLE, LED_MODES };
#define LED_LEVELS 5
#define LED_COLORS 9
#define LED_SPEEDS 3
#define LED_TIMERS 5
typedef struct { uint8_t mode, level, color, speed, timer; } led_cfg_t;   // indices into the tables
void led_ring_start(void);
led_cfg_t led_get_cfg(void);
void led_set_cfg(led_cfg_t c);           // applies, saves, wakes the ring, restarts the sleep timer
bool led_asleep(void);                   // sleep timer has run out
int led_remaining_s(void);               // seconds left on the sleep timer, 0 = none
void led_preview(uint32_t *out);         // LED_COUNT colours (0xRRGGBB) as currently shown
bool led_mode_uses_color(int mode);
bool led_mode_uses_speed(int mode);
const char *led_mode_text(int v);
const char *led_level_text(int v);
const char *led_color_text(int v);
uint32_t led_color_hex(int v);
const char *led_speed_text(int v);
const char *led_timer_text(int v);

/* printer3d.c: Bambu Lab P2S on the LAN (MQTT, Developer mode), bridged to the P2S server */
typedef struct { char type[10], color[10]; int8_t remain; bool present; char idx[8]; int16_t tmin, tmax; } p3d_tray_t;
typedef struct {
    bool connected, have_data;                  // MQTT link to the printer / at least one report received
    uint32_t last_ms, seq;                      // seq changes whenever something changed
    char state[16];                             // gcode_state: RUNNING PAUSE PREPARE FINISH FAILED IDLE
    int pct, remain, layer, layers;             // remain in minutes
    float noz, nozT, bed, bedT, cham;
    int spd, fan_part, fan_aux, fan_cham;       // spd 1..4, fans in %
    char task[96], file[96];
    int err, hms;
    uint32_t hms_attr[6], hms_code[6];
    int wifi_dbm, stage, stg;
    bool light, sd;
    int ams_count, ams_hum[4], ams_hum_raw[4];
    float ams_temp[4];
    int ams_dry_min[4], ams_dry_temp[4], ams_dry_hours[4];
    char ams_dry_fil[4][10];
    int tray_now;
    p3d_tray_t tray[16], vt;
    float nozzle_diam;
    char nozzle_type[12];
} p3d_status_t;

// what the printer detail screen shows (bits of p3d_cfg_t.show)
enum { SHOW_FILE = 1, SHOW_TIME = 2, SHOW_LAYER = 4, SHOW_TEMP = 8, SHOW_AMS = 16, SHOW_FAN = 32 };
#define SHOW_DEFAULT (SHOW_FILE | SHOW_TIME | SHOW_LAYER | SHOW_TEMP | SHOW_AMS)
typedef struct { char ip[40], serial[24], code[16], server[128], token[72]; uint16_t show; } p3d_cfg_t;
typedef struct { char ip[16], serial[24], name[32], model[16]; int64_t seen_ms; } p3d_found_t;
typedef struct { char title[48], text[160]; uint8_t level; int64_t ms; } p3d_alert_t;   // pushed by the server

void p3d_init(void);                     // locks + settings; before the UI
void p3d_start(void);                    // MQTT, discovery, server link; after Wi-Fi
bool p3d_configured(void);                  // IP, serial and access code are set
p3d_cfg_t p3d_get_cfg(void);
void p3d_set_printer(const char *ip, const char *serial, const char *code);   // NULL keeps a field
void p3d_set_show(uint16_t show);
void p3d_forget(void);                      // drop the printer (keeps server settings)
void p3d_status(p3d_status_t *out);
bool p3d_printing(const p3d_status_t *s);
const char *p3d_state_text(const p3d_status_t *s, uint32_t *color);
bool p3d_cmd(const char *action, int arg);  // pause resume stop light(0/1) speed(1..4)
bool p3d_publish(const char *json);         // raw MQTT request to the printer
int p3d_found(p3d_found_t *out, int max);   // printers heard on the LAN (SSDP), newest first
void p3d_msg(const char *m);                // short feedback shown by the printer screens
bool p3d_get_msg(char *out, size_t n);      // true while the last message is recent
int p3d_status_json(char *b, size_t n);     // status in the bridge protocol format
#include "esp_http_server.h"
void p3d_register_http(httpd_handle_t h);   // printer + server settings at http://<clock-ip>/

/* cloud.c: WebSocket link to the P2S server (same protocol as the original bridge) */
typedef enum { CLOUD_OFF, CLOUD_CONNECTING, CLOUD_ONLINE } cloud_link_t;
void cloud_start(void);
void cloud_restart(void);                   // after a settings change
cloud_link_t cloud_link(void);
void cloud_forward(const char *data, int len);   // non-status printer messages, for the server log
extern p3d_alert_t g_p3d_alert;

/* net.c */
void net_start(void);
void net_forget_wifi(void);
void net_refresh(void);                  // ask for an immediate weather update

/* ui_core.c */
void ui_init(esp_lcd_panel_handle_t panel);
void ui_run(void);
