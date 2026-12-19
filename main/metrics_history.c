#include "metrics_history.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdbool.h>
#include <string.h>

static metrics_sample_t s_ring[METRICS_HISTORY_CAPACITY];
static int      s_write_idx   = 0;
static int      s_count       = 0;
static bool     s_has_sample  = false;
static uint64_t s_last_ms     = 0;
static SemaphoreHandle_t s_mutex = NULL;

static uint8_t clamp_u8_pct(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 100.0f) return 100;
    return (uint8_t)(v + 0.5f);
}

static uint16_t clamp_u16_scaled(float v, float scale)
{
    float s = v * scale;
    if (s <= 0.0f) return 0;
    if (s >= 65535.0f) return 65535;
    return (uint16_t)(s + 0.5f);
}

void metrics_history_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }
    metrics_history_clear();
}

void metrics_history_clear(void)
{
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;
    memset(s_ring, 0, sizeof(s_ring));
    s_write_idx  = 0;
    s_count      = 0;
    s_has_sample = false;
    s_last_ms    = 0;
    if (s_mutex) xSemaphoreGive(s_mutex);
}

void metrics_history_record(const ups_metrics_t *m, uint32_t uptime_s)
{
    if (m == NULL || !m->valid) return;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;

    metrics_sample_t s = {
        .uptime_s           = uptime_s,
        .battery_charge     = clamp_u8_pct(m->battery_charge),
        .load_percent       = clamp_u8_pct(m->load_percent),
        .input_voltage_dv   = clamp_u16_scaled(m->input_voltage, 10.0f),
        .battery_voltage_cv = clamp_u16_scaled(m->battery_voltage, 100.0f),
    };
    s_ring[s_write_idx] = s;
    s_write_idx = (s_write_idx + 1) % METRICS_HISTORY_CAPACITY;
    if (s_count < METRICS_HISTORY_CAPACITY) s_count++;
    s_has_sample = true;
    s_last_ms = (uint64_t)uptime_s * 1000ULL;

    if (s_mutex) xSemaphoreGive(s_mutex);
}

void metrics_history_sample_if_due(const ups_metrics_t *m, uint64_t now_ms)
{
    if (m == NULL || !m->valid) return;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;

    bool due = (!s_has_sample) || (now_ms >= s_last_ms && (now_ms - s_last_ms) >= METRICS_HISTORY_INTERVAL_MS);
    if (due) {
        metrics_sample_t s = {
            .uptime_s           = (uint32_t)(now_ms / 1000ULL),
            .battery_charge     = clamp_u8_pct(m->battery_charge),
            .load_percent       = clamp_u8_pct(m->load_percent),
            .input_voltage_dv   = clamp_u16_scaled(m->input_voltage, 10.0f),
            .battery_voltage_cv = clamp_u16_scaled(m->battery_voltage, 100.0f),
        };
        s_ring[s_write_idx] = s;
        s_write_idx = (s_write_idx + 1) % METRICS_HISTORY_CAPACITY;
        if (s_count < METRICS_HISTORY_CAPACITY) s_count++;
        s_has_sample = true;
        s_last_ms = now_ms;
    }

    if (s_mutex) xSemaphoreGive(s_mutex);
}

int metrics_history_snapshot(metrics_sample_t *out, int max_out)
{
    if (out == NULL || max_out <= 0) return 0;
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return 0;

    int start = (s_count < METRICS_HISTORY_CAPACITY) ? 0 : s_write_idx;
    int copy_n = s_count < max_out ? s_count : max_out;
    /* If caller asks for fewer than s_count, return the most recent entries */
    if (copy_n < s_count) {
        start = (start + (s_count - copy_n)) % METRICS_HISTORY_CAPACITY;
    }
    for (int i = 0; i < copy_n; i++) {
        out[i] = s_ring[(start + i) % METRICS_HISTORY_CAPACITY];
    }

    if (s_mutex) xSemaphoreGive(s_mutex);
    return copy_n;
}
