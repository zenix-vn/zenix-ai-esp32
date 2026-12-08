// 45x WS2812 ring: clock, rainbow, breathing, solid colour, comet, night light and candle effects.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "app.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define PIN_LED   1
#define LIMIT_MA  400     // ring is fed from the USB 5 V rail
#define FRAME_MS  30

// Physical LED index (0 = first after DIN, at the wire joint; indices grow clockwise) of each
// quarter hour: 12 o'clock is the pair 22/23, 3 = 34, 6 = 0 (45), 9 = 11 (56). 10 LEDs per gap.
static const float QUARTER[5] = {22.5f, 34, 45, 56, 67.5f};
static const int MARKS[] = {22, 23, 34, 0, 11};

static const char *MODE_TXT[LED_MODES] = {"Đồng hồ", "Cầu vồng", "Hơi thở", "Màu đơn", "Sao băng", "Đèn ngủ", "Ánh nến"};
static const uint8_t LEVELS[LED_LEVELS] = {0, 25, 70, 150, 255};
static const char *LEVEL_TXT[LED_LEVELS] = {"Tắt", "Thấp", "Vừa", "Cao", "Tối đa"};
static const uint32_t COLORS[LED_COLORS] = {0xFFFFFF, 0xFF0000, 0xFF5000, 0xFFC000, 0x00FF20,
                                            0x00FFB0, 0x0040FF, 0x8000FF, 0xFF1070};
static const char *COLOR_TXT[LED_COLORS] = {"Trắng", "Đỏ", "Cam", "Vàng", "Xanh lá", "Xanh ngọc", "Xanh dương", "Tím", "Hồng"};
static const float SPEEDS[LED_SPEEDS] = {.4f, 1, 2.2f};
static const char *SPEED_TXT[LED_SPEEDS] = {"Chậm", "Vừa", "Nhanh"};
static const int TIMER_MIN[LED_TIMERS] = {0, 15, 30, 60, 120};
static const char *TIMER_TXT[LED_TIMERS] = {"Không", "15 phút", "30 phút", "1 giờ", "2 giờ"};

static led_cfg_t s_cfg = {.mode = LED_CLOCK, .level = 2, .color = 0, .speed = 1, .timer = 0};
static int64_t s_off_at;                  // esp_timer µs when the sleep timer ends, 0 = none
static volatile bool s_asleep;
static float s_px[LED_COUNT][3];          // r, g, b in 0..1
static volatile uint32_t s_view[LED_COUNT];
static uint8_t s_grb[LED_COUNT * 3];
static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;

const char *led_mode_text(int v) { return MODE_TXT[v % LED_MODES]; }
const char *led_level_text(int v) { return LEVEL_TXT[v % LED_LEVELS]; }
const char *led_color_text(int v) { return COLOR_TXT[v % LED_COLORS]; }
uint32_t led_color_hex(int v) { return COLORS[v % LED_COLORS]; }
const char *led_speed_text(int v) { return SPEED_TXT[v % LED_SPEEDS]; }
const char *led_timer_text(int v) { return TIMER_TXT[v % LED_TIMERS]; }
bool led_mode_uses_color(int m) { return m == LED_BREATH || m == LED_SOLID || m == LED_COMET; }
bool led_mode_uses_speed(int m) { return m == LED_RAINBOW || m == LED_BREATH || m == LED_COMET; }
led_cfg_t led_get_cfg(void) { return s_cfg; }
bool led_asleep(void) { return s_asleep; }
void led_preview(uint32_t *out) { memcpy(out, (const void *)s_view, sizeof s_view); }

int led_remaining_s(void) {
    if (!s_off_at || s_asleep) return 0;
    int64_t r = (s_off_at - esp_timer_get_time()) / 1000000;
    return r > 0 ? (int)r : 0;
}

void led_set_cfg(led_cfg_t c) {
    s_cfg = c;
    s_asleep = false;   // any change wakes the ring and restarts the sleep timer
    s_off_at = TIMER_MIN[c.timer % LED_TIMERS] ? esp_timer_get_time() + TIMER_MIN[c.timer % LED_TIMERS] * 60000000LL : 0;
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "ledcfg", &c, sizeof c);
    nvs_commit(h);
    nvs_close(h);
}

static void hex_rgb(uint32_t c, float *r, float *g, float *b) {
    *r = (c >> 16 & 255) / 255.0f;
    *g = (c >> 8 & 255) / 255.0f;
    *b = (c & 255) / 255.0f;
}

static void hsv(float h, float *r, float *g, float *b) {
    h = (h - floorf(h)) * 6;
    int i = (int)h;
    float f = h - i, q = 1 - f;
    switch (i % 6) {
        case 0: *r = 1, *g = f, *b = 0; break;
        case 1: *r = q, *g = 1, *b = 0; break;
        case 2: *r = 0, *g = 1, *b = f; break;
        case 3: *r = 0, *g = q, *b = 1; break;
        case 4: *r = f, *g = 0, *b = 1; break;
        default: *r = 1, *g = 0, *b = q; break;
    }
}

// f = fraction of a turn clockwise from 12 o'clock -> physical LED position (fractional)
static float clock_to_led(float f) {
    float x = (f - floorf(f)) * 4;
    int q = x >= 4 ? 3 : (int)x;
    float p = QUARTER[q] + (x - q) * (QUARTER[q + 1] - QUARTER[q]);
    return fmodf(p, LED_COUNT);
}

// pos is a physical LED position; fractional values blend between neighbours
static void add_hand(float pos, float half_width, float r, float g, float b) {
    for (int i = 0; i < LED_COUNT; i++) {
        float d = fabsf(i - pos);
        if (d > LED_COUNT / 2.0f) d = LED_COUNT - d;
        float k = 1.0f - d / half_width;
        if (k <= 0) continue;
        s_px[i][0] += r * k;
        s_px[i][1] += g * k;
        s_px[i][2] += b * k;
    }
}

static void fill(float r, float g, float b) {
    for (int i = 0; i < LED_COUNT; i++) s_px[i][0] = r, s_px[i][1] = g, s_px[i][2] = b;
}

static void draw_clock(const struct timeval *tv) {
    state_lock();
    bool synced = g_state.time_synced;
    state_unlock();
    if (!synced) {   // waiting for network time: blue comet
        float head = (tv->tv_sec % 2 + tv->tv_usec / 1e6f) * LED_COUNT / 2;
        for (int t = 0; t < 8; t++)
            add_hand(fmodf(head - t + LED_COUNT, LED_COUNT), 1, 0, .1f * (8 - t) / 8, (8 - t) / 8.0f);
        return;
    }
    struct tm tm;
    localtime_r(&tv->tv_sec, &tm);
    float sec = tm.tm_sec + tv->tv_usec / 1e6f;
    float min = tm.tm_min + sec / 60;
    float hour = tm.tm_hour % 12 + min / 60;
    for (size_t m = 0; m < sizeof MARKS / sizeof MARKS[0]; m++)   // faint 12 / 3 / 6 / 9 marks
        for (int c = 0; c < 3; c++) s_px[MARKS[m]][c] += .12f;
    add_hand(clock_to_led(hour / 12), 2.0f, 1, 0, 0);
    add_hand(clock_to_led(min / 60), 1.3f, 0, 1, 0);
    add_hand(clock_to_led(sec / 60), 1.0f, 0, 0, 1);
}

static void render(float t, const struct timeval *tv) {
    static float flick[LED_COUNT];
    led_cfg_t c = s_cfg;
    float sp = SPEEDS[c.speed % LED_SPEEDS], r, g, b;
    hex_rgb(COLORS[c.color % LED_COLORS], &r, &g, &b);
    memset(s_px, 0, sizeof s_px);
    switch (c.mode) {
        case LED_RAINBOW:
            for (int i = 0; i < LED_COUNT; i++) hsv((float)i / LED_COUNT + t * .12f * sp, &s_px[i][0], &s_px[i][1], &s_px[i][2]);
            break;
        case LED_BREATH: {
            float k = .06f + .94f * (.5f - .5f * cosf(t * sp * 1.6f));
            fill(r * k, g * k, b * k);
            break;
        }
        case LED_SOLID: fill(r, g, b); break;
        case LED_COMET: {
            float head = fmodf(t * sp * 22, LED_COUNT);
            for (int k = 0; k < 12; k++) {
                float a = (12 - k) / 12.0f;
                add_hand(fmodf(head - k + LED_COUNT, LED_COUNT), 1, r * a * a, g * a * a, b * a * a);
            }
            break;
        }
        case LED_NIGHT: {   // dim warm glow, every LED
            float k = .45f + .05f * sinf(t * .5f);
            fill(1 * k, .38f * k, .08f * k);
            break;
        }
        case LED_CANDLE:
            for (int i = 0; i < LED_COUNT; i++) {
                float target = .45f + .55f * (esp_random() % 1000) / 1000.0f;
                flick[i] += (target - flick[i]) * .25f;
                s_px[i][0] = flick[i];
                s_px[i][1] = flick[i] * flick[i] * .42f;
                s_px[i][2] = flick[i] * flick[i] * .05f;
            }
            break;
        default: draw_clock(tv); break;
    }
}

static void show(float fade) {
    float scale = LEVELS[s_cfg.level % LED_LEVELS] * fade, sum = 0;
    for (int i = 0; i < LED_COUNT; i++)
        for (int c = 0; c < 3; c++) {
            if (s_px[i][c] > 1) s_px[i][c] = 1;
            sum += s_px[i][c] * scale;
        }
    float ma = sum / 255.0f * 20.0f;      // about 20 mA per colour at full duty
    if (ma > LIMIT_MA) scale *= LIMIT_MA / ma;
    bool on = scale > 0;
    for (int i = 0; i < LED_COUNT; i++) {
        s_grb[i * 3 + 0] = s_px[i][1] * scale;
        s_grb[i * 3 + 1] = s_px[i][0] * scale;
        s_grb[i * 3 + 2] = s_px[i][2] * scale;
        // on-screen preview: full colour (sqrt lifts dim pixels so they stay visible)
        uint32_t v = 0;
        if (on)
            for (int c = 0; c < 3; c++) v = v << 8 | (uint32_t)(sqrtf(s_px[i][c]) * 255);
        s_view[i] = v;
    }
    rmt_transmit_config_t tx = {0};
    if (rmt_transmit(s_chan, s_enc, s_grb, sizeof s_grb, &tx) == ESP_OK)
        rmt_tx_wait_all_done(s_chan, 100);
}

static void ring_task(void *arg) {
    if (s_cfg.level) {   // power-on self-test: whole ring white at medium brightness for 1.5 s
        fill(.5f, .5f, .5f);
        show((float)LEVELS[2] / LEVELS[s_cfg.level]);
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    while (1) {
        int64_t now = esp_timer_get_time();
        float fade = 1;
        if (s_off_at && !s_asleep) {   // sleep timer: fade out over the last 60 s
            int64_t left = s_off_at - now;
            if (left <= 0) s_asleep = true;
            else if (left < 60000000) fade = left / 60000000.0f;
        }
        if (s_asleep) fade = 0;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        render(now / 1e6f, &tv);
        show(fade);
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

void led_ring_start(void) {
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READONLY, &h) == ESP_OK) {
        led_cfg_t c;
        size_t n = sizeof c;
        if (nvs_get_blob(h, "ledcfg", &c, &n) == ESP_OK && n == sizeof c && c.mode < LED_MODES &&
            c.level < LED_LEVELS && c.color < LED_COLORS && c.speed < LED_SPEEDS && c.timer < LED_TIMERS)
            s_cfg = c;
        nvs_close(h);
    }
    s_cfg.timer = 0;   // a sleep timer does not survive a reboot
    rmt_tx_channel_config_t cfg = {
        .gpio_num = PIN_LED, .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 96,      // both TX blocks: fewer refills while Wi-Fi is busy
        .trans_queue_depth = 1, .intr_priority = 3,
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&cfg, &s_chan));
    rmt_bytes_encoder_config_t enc = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},
        .flags.msb_first = 1,
    };
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&enc, &s_enc));
    ESP_ERROR_CHECK(rmt_enable(s_chan));
    xTaskCreate(ring_task, "led_ring", 3072, NULL, 4, NULL);
}
