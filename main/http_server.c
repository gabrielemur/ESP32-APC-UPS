#include "http_server.h"
#include "mdns_manager.h"
#include "apc_hid_parser.h"
#include "hid_debug.h"
#include "hid_pdc.h"
#include "ups_map.h"
#include "usb_host_manager.h"
#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "metrics_history.h"
#include "led_status.h"
#include "web_theme.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "http_server";

/* ═══════════════ Log Ring Buffer ═══════════════ */
#define LOG_RING_SIZE 80
#define LOG_LINE_LEN  200

static char log_ring[LOG_RING_SIZE][LOG_LINE_LEN];
static int  log_write_idx = 0;
static int  log_count     = 0;
static SemaphoreHandle_t log_mutex = NULL;
static vprintf_like_t    original_vprintf_fn = NULL;

static app_config_t *current_config = NULL;

/* Drop ANSI CSI sequences (ESP_LOG colour codes) in place. The serial console
   renders them; the web log view would print them as literal "[0;32m". */
static void strip_ansi(char *s)
{
    char *w = s;
    for (const char *r = s; *r; ) {
        if (r[0] == '\033' && r[1] == '[') {
            r += 2;
            while (*r && (*r < '@' || *r > '~')) r++;  /* parameter + intermediate bytes */
            if (*r) r++;                                /* final byte */
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static int capture_vprintf(const char *fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);

    if (log_mutex && xSemaphoreTake(log_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
        vsnprintf(log_ring[log_write_idx], LOG_LINE_LEN, fmt, copy);
        strip_ansi(log_ring[log_write_idx]);
        int len = strlen(log_ring[log_write_idx]);
        if (len > 0 && log_ring[log_write_idx][len - 1] == '\n')
            log_ring[log_write_idx][len - 1] = '\0';
        log_write_idx = (log_write_idx + 1) % LOG_RING_SIZE;
        if (log_count < LOG_RING_SIZE) log_count++;
        xSemaphoreGive(log_mutex);
    }
    va_end(copy);

    if (original_vprintf_fn)
        return original_vprintf_fn(fmt, args);
    return vprintf(fmt, args);
}

/* ═══════════════ URL Decode / Form Parse ═══════════════ */

static void url_decode_n(char *dst, const char *src, size_t src_len, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t si = 0, di = 0;
    while (si < src_len && di < dst_size - 1) {
        if (src[si] == '+') {
            dst[di++] = ' ';
            si++;
        } else if (src[si] == '%' &&
                   si + 2 < src_len &&
                   isxdigit((unsigned char)src[si + 1]) &&
                   isxdigit((unsigned char)src[si + 2])) {
            char hex[3] = { src[si + 1], src[si + 2], 0 };
            dst[di++] = (char)strtol(hex, NULL, 16);
            si += 3;
        } else {
            dst[di++] = src[si++];
        }
    }
    dst[di] = '\0';
}

static bool get_form_value(const char *body, const char *key, char *value, size_t value_size)
{
    char search[64];
    snprintf(search, sizeof(search), "%s=", key);

    const char *p = body;
    const char *start = NULL;
    while ((start = strstr(p, search)) != NULL) {
        /* make sure we matched the full key, not a suffix of another key */
        if (start == body || *(start - 1) == '&') {
            break;
        }
        p = start + 1;
    }
    if (!start) return false;

    start += strlen(search);
    const char *end = strchr(start, '&');
    size_t len = end ? (size_t)(end - start) : strlen(start);

    url_decode_n(value, start, len, value_size);
    return true;
}

/* Sanitize an MQTT-topic-safe slug: lowercase, keep [a-z0-9_-], drop the rest. */
static void sanitize_slug(char *dst, const char *src, size_t dst_size)
{
    size_t di = 0;
    for (; *src && di < dst_size - 1; src++) {
        char c = *src;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
            dst[di++] = c;
    }
    dst[di] = '\0';
}

/* Sanitize a JSON-safe display name: strip quotes, backslashes and control chars. */
static void sanitize_name(char *dst, const char *src, size_t dst_size)
{
    size_t di = 0;
    for (; *src && di < dst_size - 1; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\' || c < 0x20) continue;
        dst[di++] = (char)c;
    }
    dst[di] = '\0';
}

static void trim_whitespace(char *s)
{
    if (s == NULL) return;
    char *start = s;
    while (*start && isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    if (start != s) memmove(s, start, len + 1);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool is_blank(const char *s)
{
    if (s == NULL) return true;
    for (; *s; s++) {
        if (!isspace((unsigned char)*s)) return false;
    }
    return true;
}

static bool mqtt_url_is_valid(const char *url)
{
    if (url == NULL || url[0] == '\0') return true;
    const char *prefixes[] = { "mqtt://", "mqtts://", "ws://", "wss://" };
    size_t prefix_len = 0;
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t plen = strlen(prefixes[i]);
        if (strncmp(url, prefixes[i], plen) == 0) {
            prefix_len = plen;
            break;
        }
    }
    if (prefix_len == 0 || url[prefix_len] == '\0') return false;
    for (const char *p = url; *p; p++) {
        if (isspace((unsigned char)*p)) return false;
    }
    return true;
}

static bool ota_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    return (running != NULL &&
            esp_ota_get_state_partition(running, &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY);
}

/* ═══════════════ Config Load / Save (NVS) ═══════════════ */

esp_err_t config_load(app_config_t *config)
{
    /* Kconfig defaults */
    strlcpy(config->wifi_ssid, CONFIG_WIFI_SSID,       sizeof(config->wifi_ssid));
    strlcpy(config->wifi_pass, CONFIG_WIFI_PASSWORD,    sizeof(config->wifi_pass));
    strlcpy(config->mqtt_url,  CONFIG_MQTT_BROKER_URL,  sizeof(config->mqtt_url));
    strlcpy(config->mqtt_user, CONFIG_MQTT_USERNAME,     sizeof(config->mqtt_user));
    strlcpy(config->mqtt_pass, CONFIG_MQTT_PASSWORD,     sizeof(config->mqtt_pass));
    config->publish_interval_ms = CONFIG_MQTT_PUBLISH_INTERVAL_MS;
    if (config->publish_interval_ms < 5000 || config->publish_interval_ms > 300000) {
        config->publish_interval_ms = 60000;
    }
    config->device_slug[0] = '\0';   /* blank => MAC-derived id */
    config->device_name[0] = '\0';   /* blank => "UPS-XXXX" */
    config->mdns_enabled = true;
    config->mdns_hostname[0] = '\0'; /* blank => normalized device_name / "ups-xxxx" */
#ifdef CONFIG_STATUS_LED_ENABLED
    config->led_enabled = true;
    config->led_gpio = CONFIG_STATUS_LED_GPIO;
#ifdef CONFIG_STATUS_LED_WS2812
    config->led_ws2812 = true;
#else
    config->led_ws2812 = false;
#endif
#ifdef CONFIG_STATUS_LED_ACTIVE_LOW
    config->led_active_low = true;
#else
    config->led_active_low = false;
#endif
#else
    config->led_enabled = false;
    config->led_gpio = 48;
    config->led_ws2812 = true;
    config->led_active_low = false;
#endif
#ifdef CONFIG_WIFI_PS_NONE
    config->wifi_ps_none = true;
#else
    config->wifi_ps_none = false;
#endif
    config->provisioned = (config->wifi_ssid[0] != '\0');

    /* Override from NVS if previously saved */
    nvs_handle_t nvs;
    if (nvs_open("config", NVS_READONLY, &nvs) == ESP_OK) {
        size_t len;
        len = sizeof(config->wifi_ssid);
        if (nvs_get_str(nvs, "wifi_ssid", config->wifi_ssid, &len) == ESP_OK) {
            config->provisioned = (config->wifi_ssid[0] != '\0');
        }
        len = sizeof(config->wifi_pass);  nvs_get_str(nvs, "wifi_pass", config->wifi_pass, &len);
        len = sizeof(config->mqtt_url);   nvs_get_str(nvs, "mqtt_url",  config->mqtt_url,  &len);
        len = sizeof(config->mqtt_user);  nvs_get_str(nvs, "mqtt_user", config->mqtt_user, &len);
        len = sizeof(config->mqtt_pass);  nvs_get_str(nvs, "mqtt_pass", config->mqtt_pass, &len);
        uint32_t interval_ms = 0;
        if (nvs_get_u32(nvs, "pub_interval", &interval_ms) == ESP_OK &&
            interval_ms >= 5000 && interval_ms <= 300000) {
            config->publish_interval_ms = interval_ms;
        }
        len = sizeof(config->device_slug); nvs_get_str(nvs, "dev_slug", config->device_slug, &len);
        len = sizeof(config->device_name); nvs_get_str(nvs, "dev_name", config->device_name, &len);
        len = sizeof(config->mdns_hostname); nvs_get_str(nvs, "mdns_host", config->mdns_hostname, &len);

        uint8_t u8v = 0;
        if (nvs_get_u8(nvs, "mdns_en", &u8v) == ESP_OK) config->mdns_enabled = (u8v != 0);
        if (nvs_get_u8(nvs, "led_en", &u8v) == ESP_OK) config->led_enabled = (u8v != 0);
        if (nvs_get_u8(nvs, "led_gpio", &u8v) == ESP_OK && led_status_pin_is_safe((int)u8v)) {
            config->led_gpio = (int8_t)u8v;
        }
        if (nvs_get_u8(nvs, "led_ws", &u8v) == ESP_OK) config->led_ws2812 = (u8v != 0);
        if (nvs_get_u8(nvs, "led_actlow", &u8v) == ESP_OK) config->led_active_low = (u8v != 0);
        if (nvs_get_u8(nvs, "wifi_ps_none", &u8v) == ESP_OK) config->wifi_ps_none = (u8v != 0);

        nvs_close(nvs);
        ESP_LOGI(TAG, "Config loaded from NVS (overrides applied)");
    } else {
        ESP_LOGI(TAG, "No NVS config found, using Kconfig defaults");
    }

    return ESP_OK;
}

static esp_err_t config_save(const app_config_t *config)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("config", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    if (err == ESP_OK) err = nvs_set_str(nvs, "wifi_ssid", config->wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(nvs, "wifi_pass", config->wifi_pass);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_url",  config->mqtt_url);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_user", config->mqtt_user);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mqtt_pass", config->mqtt_pass);
    if (err == ESP_OK) err = nvs_set_u32(nvs, "pub_interval", config->publish_interval_ms);
    if (err == ESP_OK) err = nvs_set_str(nvs, "dev_slug", config->device_slug);
    if (err == ESP_OK) err = nvs_set_str(nvs, "dev_name", config->device_name);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "mdns_en",     config->mdns_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(nvs, "mdns_host",   config->mdns_hostname);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "led_en",     config->led_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "led_gpio",   (uint8_t)config->led_gpio);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "led_ws",     config->led_ws2812 ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "led_actlow", config->led_active_low ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "wifi_ps_none", config->wifi_ps_none ? 1 : 0);

    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

/* ═══════════════ HTML Helpers ═══════════════ */

static void html_escape(char *dst, const char *src, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t di = 0;
    for (; *src; src++) {
        const char *rep = NULL;
        size_t rlen = 0;
        switch (*src) {
            case '<':  rep = "&lt;";   rlen = 4; break;
            case '>':  rep = "&gt;";   rlen = 4; break;
            case '&':  rep = "&amp;";  rlen = 5; break;
            case '"':  rep = "&quot;"; rlen = 6; break;
            case '\'': rep = "&#39;";  rlen = 5; break;
            default:
                if (di + 1 >= dst_size) {
                    dst[di] = '\0';
                    return;
                }
                dst[di++] = *src;
                continue;
        }
        if (di + rlen >= dst_size) break;
        memcpy(dst + di, rep, rlen);
        di += rlen;
    }
    dst[di] = '\0';
}

static void json_escape(char *dst, const char *src, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t di = 0;
    while (*src && di + 7 < dst_size) {
        unsigned char c = (unsigned char)*src++;
        switch (c) {
            case '"':  dst[di++] = '\\'; dst[di++] = '"';  break;
            case '\\': dst[di++] = '\\'; dst[di++] = '\\'; break;
            default:
                if (c < 0x20) {
                    int w = snprintf(dst + di, dst_size - di, "\\u%04x", c);
                    if (w > 0) {
                        size_t rem = dst_size - di - 1;
                        di += ((size_t)w < rem) ? (size_t)w : rem;
                    }
                } else {
                    dst[di++] = (char)c;
                }
        }
    }
    dst[di] = '\0';
}

/* ═══════════════ Page Header & Navigation ═══════════════ */

static void set_no_cache(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static void send_page_header(httpd_req_t *req, const char *title, const char *active_path, bool auto_refresh)
{
    (void)auto_refresh;
    char nav[512];
    httpd_resp_sendstr_chunk(req,
        "<!DOCTYPE html><html lang='en'><head>"
        "<meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>");
    httpd_resp_sendstr_chunk(req, GMG_FAVICON_LINK);
    httpd_resp_sendstr_chunk(req, "<title>");
    httpd_resp_sendstr_chunk(req, title);
    httpd_resp_sendstr_chunk(req, "</title><style>");
    httpd_resp_sendstr_chunk(req, GMG_PAGE_STYLE);
    httpd_resp_sendstr_chunk(req, "</style></head><body><div class='hdr'>");
    httpd_resp_sendstr_chunk(req, GMG_LOGO_DARK_SVG);
    httpd_resp_sendstr_chunk(req, "<div class='hdr-txt'><h1>");
    httpd_resp_sendstr_chunk(req, title);
    httpd_resp_sendstr_chunk(req,
        "</h1><div class='sub'><span>ESP32-S3 USB HID &rarr; MQTT</span>"
        "<span class='ver'>v" HMS_ESP_APC_VERSION "</span></div></div></div>");

    bool is_home = (active_path != NULL && strcmp(active_path, "/") == 0);
    bool is_cfg  = (active_path != NULL && strcmp(active_path, "/config") == 0);
    bool is_stat = (active_path != NULL && strcmp(active_path, "/status") == 0);
    snprintf(nav, sizeof(nav),
        "<nav class='nav' aria-label='Main navigation'>"
        "<a href='/'%s%s>Home</a>"
        "<a href='/config'%s%s>Config</a>"
        "<a href='/status'%s%s>Logs</a>"
        "<a href='/hid'>HID</a>"
        "</nav>",
        is_home ? " class='active'" : "", is_home ? " aria-current='page'" : "",
        is_cfg  ? " class='active'" : "", is_cfg  ? " aria-current='page'" : "",
        is_stat ? " class='active'" : "", is_stat ? " aria-current='page'" : "");
    httpd_resp_sendstr_chunk(req, nav);
}

/* ═══════════════ GET /api/metrics & GET /api/logs ═══════════════ */

static esp_err_t api_metrics_handler(httpd_req_t *req)
{
    set_no_cache(req);
    httpd_resp_set_type(req, "application/json");

    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);
    ups_metrics_t m;
    apc_hid_get_metrics_snapshot(&m);
    if (m.valid) {
        metrics_history_sample_if_due(&m, now_ms);
    }

    char ip_str[20] = {0};
    bool has_ip = wifi_get_ip_str(ip_str, sizeof(ip_str));
    int rssi = 0;
    bool has_rssi = wifi_get_rssi(&rssi);

    char ssid_j[160], ip_j[48], status_j[160], beeper_j[64], stest_j[160];
    char mfg_j[128], model_j[128], serial_j[96], fw_j[96], chem_j[64];
    json_escape(ssid_j,   current_config->wifi_ssid, sizeof(ssid_j));
    json_escape(ip_j,     has_ip ? ip_str : "",      sizeof(ip_j));
    json_escape(status_j, m.status_string,           sizeof(status_j));
    json_escape(beeper_j, m.beeper_status,           sizeof(beeper_j));
    json_escape(stest_j,  m.self_test_result,        sizeof(stest_j));
    json_escape(mfg_j,    m.ups_manufacturer,        sizeof(mfg_j));
    json_escape(model_j,  m.ups_model,               sizeof(model_j));
    json_escape(serial_j, m.ups_serial,              sizeof(serial_j));
    json_escape(fw_j,     m.firmware_version,        sizeof(fw_j));
    json_escape(chem_j,   m.battery_type,            sizeof(chem_j));

    char buf[1024];
    snprintf(buf, sizeof(buf),
        "{\"uptime_s\":%lu,\"valid\":%s,\"portal\":%s,"
        "\"wifi\":{\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":",
        (unsigned long)(now_ms / 1000ULL),
        m.valid ? "true" : "false",
        wifi_portal_active() ? "true" : "false",
        wifi_is_connected() ? "true" : "false",
        ssid_j, ip_j);
    httpd_resp_sendstr_chunk(req, buf);

    if (has_rssi) {
        snprintf(buf, sizeof(buf), "%d", rssi);
        httpd_resp_sendstr_chunk(req, buf);
    } else {
        httpd_resp_sendstr_chunk(req, "null");
    }

    snprintf(buf, sizeof(buf),
        "},\"mqtt\":{\"enabled\":%s,\"connected\":%s},"
        "\"usb\":{\"connected\":%s},"
        "\"ups\":{\"status\":\"%s\",\"online\":%s,\"discharging\":%s,\"charging\":%s,"
        "\"low_battery\":%s,\"overload\":%s,\"replace_battery\":%s,\"boost\":%s,\"trim\":%s,"
        "\"battery_charge\":%.1f,\"battery_voltage\":%.2f,\"battery_voltage_nominal\":%.1f,"
        "\"battery_runtime\":%.0f,\"battery_charge_low\":%.0f,"
        "\"input_voltage\":%.1f,\"input_voltage_nominal\":%.1f,"
        "\"transfer_low\":%.0f,\"transfer_high\":%.0f,"
        "\"load_percent\":%.1f,\"nominal_power\":%.0f,",
        current_config->mqtt_url[0] != '\0' ? "true" : "false",
        mqtt_is_connected() ? "true" : "false",
        usb_ups_is_connected() ? "true" : "false",
        status_j,
        m.status.online ? "true" : "false",
        m.status.discharging ? "true" : "false",
        m.status.charging ? "true" : "false",
        m.status.low_battery ? "true" : "false",
        m.status.overload ? "true" : "false",
        m.status.replace_battery ? "true" : "false",
        m.status.boost ? "true" : "false",
        m.status.trim ? "true" : "false",
        (double)m.battery_charge, (double)m.battery_voltage, (double)m.battery_nominal_voltage,
        (double)m.battery_runtime, (double)m.low_battery_charge_threshold,
        (double)m.input_voltage, (double)m.input_voltage_nominal,
        (double)m.low_voltage_transfer, (double)m.high_voltage_transfer,
        (double)m.load_percent, (double)m.nominal_power);
    httpd_resp_sendstr_chunk(req, buf);

    snprintf(buf, sizeof(buf),
        "\"beeper\":\"%s\",\"self_test\":\"%s\","
        "\"manufacturer\":\"%s\",\"model\":\"%s\",\"serial\":\"%s\","
        "\"firmware\":\"%s\",\"chemistry\":\"%s\"},\"history\":[",
        beeper_j, stest_j, mfg_j, model_j, serial_j, fw_j, chem_j);
    httpd_resp_sendstr_chunk(req, buf);

    metrics_sample_t hist[METRICS_HISTORY_CAPACITY];
    int n = metrics_history_snapshot(hist, METRICS_HISTORY_CAPACITY);
    for (int i = 0; i < n; i++) {
        snprintf(buf, sizeof(buf), "%s[%lu,%u,%u,%.1f,%.2f]",
                 i ? "," : "",
                 (unsigned long)hist[i].uptime_s,
                 (unsigned)hist[i].battery_charge,
                 (unsigned)hist[i].load_percent,
                 (double)hist[i].input_voltage_dv / 10.0,
                 (double)hist[i].battery_voltage_cv / 100.0);
        httpd_resp_sendstr_chunk(req, buf);
    }

    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t api_logs_handler(httpd_req_t *req)
{
    set_no_cache(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");

    if (log_mutex && xSemaphoreTake(log_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        int start = (log_count < LOG_RING_SIZE) ? 0 : log_write_idx;
        int count = (log_count < LOG_RING_SIZE) ? log_count : LOG_RING_SIZE;
        for (int i = 0; i < count; i++) {
            int idx = (start + i) % LOG_RING_SIZE;
            char escaped[448];
            json_escape(escaped, log_ring[idx], sizeof(escaped));
            if (i > 0) httpd_resp_sendstr_chunk(req, ",");
            httpd_resp_sendstr_chunk(req, "\"");
            httpd_resp_sendstr_chunk(req, escaped);
            httpd_resp_sendstr_chunk(req, "\"");
        }
        xSemaphoreGive(log_mutex);
    }

    httpd_resp_sendstr_chunk(req, "]");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* ═══════════════ GET / — UPS Dashboard (STA mode) ═══════════════ */

static esp_err_t dashboard_handler(httpd_req_t *req)
{
    set_no_cache(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");

    send_page_header(req, "APC UPS Dashboard", "/", false);

    /* Hero status banner */
    httpd_resp_sendstr_chunk(req,
        "<div id='hero' class='hero st-off' role='status' aria-live='polite'>"
        "<div class='hero-ico' aria-hidden='true'>"
        "<svg width='24' height='24' viewBox='0 0 24 24' fill='none' stroke='#38B6FF' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
        "<path d='M13 2L3 14h9l-1 8 10-12h-9l1-8z'/></svg></div>"
        "<div class='hero-main'>"
        "<div id='hero_st' class='hero-st'>Loading UPS...</div>"
        "<div id='hero_sub' class='hero-sub'>Connecting to telemetry endpoint</div>"
        "</div>"
        "<button type='button' id='btn_pause' class='btn-sec btn-sm' onclick='togglePause()'>Pause</button>"
        "</div>");

    /* Live status strip */
    httpd_resp_sendstr_chunk(req,
        "<div class='strip'>"
        "<span class='pill'><span id='d_wifi' class='dot dim'></span><span id='p_wifi'>WiFi: --</span></span>"
        "<span class='pill'><span id='d_mqtt' class='dot dim'></span><span id='p_mqtt'>MQTT: --</span></span>"
        "<span class='pill'><span id='d_usb' class='dot dim'></span><span id='p_usb'>UPS: --</span></span>"
        "</div>");

    /* Semi-circular SVG gauges */
    httpd_resp_sendstr_chunk(req,
        "<div class='gauges'>"
        "<div class='gauge'>"
        "<svg viewBox='0 0 140 80' role='img' aria-label='Battery charge gauge'>"
        "<path d='M14 72A56 56 0 0 1 126 72' fill='none' stroke='#16325F' stroke-width='12' stroke-linecap='round'/>"
        "<path id='g_bat_arc' class='g-arc' d='M14 72A56 56 0 0 1 126 72' fill='none' stroke='#34D399' stroke-width='12' stroke-linecap='round' stroke-dasharray='175.93' stroke-dashoffset='175.93'/>"
        "</svg>"
        "<div id='g_bat_val' class='g-val'>--%</div>"
        "<div class='g-lbl'>Battery Charge</div>"
        "<div id='g_bat_sub' class='g-sub'>--</div>"
        "</div>"
        "<div class='gauge'>"
        "<svg viewBox='0 0 140 80' role='img' aria-label='UPS load gauge'>"
        "<path d='M14 72A56 56 0 0 1 126 72' fill='none' stroke='#16325F' stroke-width='12' stroke-linecap='round'/>"
        "<path id='g_load_arc' class='g-arc' d='M14 72A56 56 0 0 1 126 72' fill='none' stroke='#38B6FF' stroke-width='12' stroke-linecap='round' stroke-dasharray='175.93' stroke-dashoffset='175.93'/>"
        "</svg>"
        "<div id='g_load_val' class='g-val'>--%</div>"
        "<div class='g-lbl'>UPS Load</div>"
        "<div id='g_load_sub' class='g-sub'>--</div>"
        "</div>"
        "</div>");

    /* 4 KPI cards */
    httpd_resp_sendstr_chunk(req,
        "<div class='kpis'>"
        "<div class='kpi'><div class='kpi-lbl'>Runtime</div><div id='k_rt' class='kpi-val'>--</div><div id='k_rt_s' class='kpi-sub'>--</div></div>"
        "<div class='kpi'><div class='kpi-lbl'>Input Voltage</div><div id='k_vin' class='kpi-val'>--</div><div id='k_vin_s' class='kpi-sub'>--</div></div>"
        "<div class='kpi'><div class='kpi-lbl'>Battery Voltage</div><div id='k_vb' class='kpi-val'>--</div><div id='k_vb_s' class='kpi-sub'>--</div></div>"
        "<div class='kpi'><div class='kpi-lbl' id='k_p_lbl'>Power</div><div id='k_p' class='kpi-val'>--</div><div id='k_p_s' class='kpi-sub'>--</div></div>"
        "</div>");

    /* Trend chart 1: Battery & Load (60 min) */
    httpd_resp_sendstr_chunk(req,
        "<div class='card'><h2>Battery &amp; Load (60 min)</h2>"
        "<svg id='ch_bl' class='chart-svg' viewBox='0 0 360 140' role='img' aria-label='Battery charge and UPS load trend over 60 minutes'></svg>"
        "<div class='chart-leg'>"
        "<span><i class='sw'></i>Battery %</span>"
        "<span><i class='sw dash'></i>Load %</span>"
        "<span id='ch_bl_meta' class='muted' style='margin-left:auto'>--</span>"
        "</div></div>");

    /* Trend chart 2: Input Voltage (60 min) */
    httpd_resp_sendstr_chunk(req,
        "<div class='card'><h2>Input Voltage (60 min)</h2>"
        "<svg id='ch_vin' class='chart-svg' viewBox='0 0 360 140' role='img' aria-label='Input voltage trend over 60 minutes'></svg>"
        "<div class='chart-leg'>"
        "<span><i class='sw' style='border-top-color:var(--ok)'></i>Input V</span>"
        "<span><i class='sw ref'></i>Nominal V</span>"
        "<span id='ch_vin_meta' class='muted' style='margin-left:auto'>--</span>"
        "</div></div>");

    /* Accessible fallback table */
    httpd_resp_sendstr_chunk(req,
        "<details class='adv'><summary>Detailed Values</summary>"
        "<table style='margin-top:8px'><tbody id='det_body'><tr><td class='muted'>Waiting for UPS data...</td></tr></tbody></table>"
        "</details>");

    /* UPS Identity card */
    httpd_resp_sendstr_chunk(req,
        "<div class='card'><h2>UPS Identity</h2>"
        "<table>"
        "<tr><th>Model</th><td id='id_model' class='val'>--</td></tr>"
        "<tr><th>Manufacturer</th><td id='id_mfg' class='val'>--</td></tr>"
        "<tr><th>Serial</th><td id='id_ser' class='val'>--</td></tr>"
        "<tr><th>UPS Firmware</th><td id='id_fw' class='val'>--</td></tr>"
        "<tr><th>Battery Chemistry</th><td id='id_chem' class='val'>--</td></tr>"
        "<tr><th>Beeper</th><td id='id_beep' class='val'>--</td></tr>"
        "</table></div>");

    /* Client-side dashboard renderer (pure inline SVG, zero external deps) */
    httpd_resp_sendstr_chunk(req,
        "<script>"
        "var paused=false,ARC=175.93,pollTimer=null;"
        "function $(id){return document.getElementById(id);}"
        "function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}"
        "function setArc(id,pct,color){"
        "var el=$(id),p=Math.max(0,Math.min(100,isNaN(pct)?0:pct));"
        "el.setAttribute('stroke-dashoffset',(ARC*(1-p/100)).toFixed(2));"
        "el.setAttribute('stroke',color);}"
        "function setPill(dotId,txtId,cls,txt){"
        "$(dotId).className='dot '+cls;$(txtId).textContent=txt;}"
        "function drawBL(hist){"
        "var W=360,H=140,L=34,R=10,T=12,B=22,pw=W-L-R,ph=H-T-B,o=[];"
        "[0,50,100].forEach(function(v){var y=T+ph*(1-v/100);"
        "o.push(\"<line x1='\"+L+\"' y1='\"+y.toFixed(1)+\"' x2='\"+(W-R)+\"' y2='\"+y.toFixed(1)+\"' stroke='#1B4079' stroke-width='1' stroke-dasharray='2 3'/>\");"
        "o.push(\"<text x='\"+(L-5)+\"' y='\"+(y+3.5).toFixed(1)+\"' fill='#8BA6CC' font-size='9' text-anchor='end'>\"+v+\"%</text>\");});"
        "if(!hist||hist.length<2){"
        "o.push(\"<text x='\"+(L+pw/2)+\"' y='\"+(T+ph/2)+\"' fill='#8BA6CC' font-size='11' text-anchor='middle'>Collecting 60-min history (1 pt/min)...</text>\");"
        "if(hist&&hist.length===1){var bx=L+pw/2,by=T+ph*(1-hist[0][1]/100),ly=T+ph*(1-hist[0][2]/100);"
        "o.push(\"<circle cx='\"+bx+\"' cy='\"+by.toFixed(1)+\"' r='3.5' fill='#38B6FF'/>\");"
        "o.push(\"<circle cx='\"+bx+\"' cy='\"+ly.toFixed(1)+\"' r='3.5' fill='#FF9100'/>\");}"
        "$('ch_bl').innerHTML=o.join('');$('ch_bl_meta').textContent=(hist?hist.length:0)+' pts';return;}"
        "var n=hist.length,bp=[],lp=[];"
        "for(var i=0;i<n;i++){var x=L+(pw*i)/(n-1);"
        "bp.push(x.toFixed(1)+','+(T+ph*(1-hist[i][1]/100)).toFixed(1));"
        "lp.push(x.toFixed(1)+','+(T+ph*(1-hist[i][2]/100)).toFixed(1));}"
        "var base=(T+ph).toFixed(1);"
        "o.push(\"<polygon points='\"+L+','+base+' '+bp.join(' ')+' '+(W-R)+','+base+\"' fill='rgba(56,182,255,0.14)'/>\");"
        "o.push(\"<polyline points='\"+bp.join(' ')+\"' fill='none' stroke='#38B6FF' stroke-width='2.2' stroke-linejoin='round'/>\");"
        "o.push(\"<polyline points='\"+lp.join(' ')+\"' fill='none' stroke='#FF9100' stroke-width='2' stroke-dasharray='5 4' stroke-linejoin='round'/>\");"
        "var ageMin=Math.max(1,Math.round((hist[n-1][0]-hist[0][0])/60));"
        "o.push(\"<text x='\"+L+\"' y='\"+(H-6)+\"' fill='#8BA6CC' font-size='9'>-\"+ageMin+\"m</text>\");"
        "o.push(\"<text x='\"+(W-R)+\"' y='\"+(H-6)+\"' fill='#8BA6CC' font-size='9' text-anchor='end'>now</text>\");"
        "$('ch_bl').innerHTML=o.join('');$('ch_bl_meta').textContent=n+' pts ('+ageMin+'m)';}"
        "function drawVin(hist,nom){"
        "var W=360,H=140,L=34,R=10,T=12,B=22,pw=W-L-R,ph=H-T-B,o=[];"
        "if(!hist||hist.length<2){"
        "var cy=T+ph/2;"
        "o.push(\"<line x1='\"+L+\"' y1='\"+cy+\"' x2='\"+(W-R)+\"' y2='\"+cy+\"' stroke='#1B4079' stroke-width='1' stroke-dasharray='2 3'/>\");"
        "o.push(\"<text x='\"+(L+pw/2)+\"' y='\"+(cy-6)+\"' fill='#8BA6CC' font-size='11' text-anchor='middle'>Collecting 60-min history (1 pt/min)...</text>\");"
        "$('ch_vin').innerHTML=o.join('');$('ch_vin_meta').textContent=(hist?hist.length:0)+' pts';return;}"
        "var mn=1e9,mx=-1e9;hist.forEach(function(h){if(h[3]<mn)mn=h[3];if(h[3]>mx)mx=h[3];});"
        "if(nom>0){if(nom<mn)mn=nom;if(nom>mx)mx=nom;}"
        "var pad=Math.max(4,(mx-mn)*0.15);mn=Math.floor(mn-pad);mx=Math.ceil(mx+pad);if(mx<=mn)mx=mn+10;"
        "[mn,Math.round((mn+mx)/2),mx].forEach(function(v){var y=T+ph*(1-(v-mn)/(mx-mn));"
        "o.push(\"<line x1='\"+L+\"' y1='\"+y.toFixed(1)+\"' x2='\"+(W-R)+\"' y2='\"+y.toFixed(1)+\"' stroke='#1B4079' stroke-width='1' stroke-dasharray='2 3'/>\");"
        "o.push(\"<text x='\"+(L-5)+\"' y='\"+(y+3.5).toFixed(1)+\"' fill='#8BA6CC' font-size='9' text-anchor='end'>\"+v+\"V</text>\");});"
        "if(nom>0){var ny=T+ph*(1-(nom-mn)/(mx-mn));"
        "o.push(\"<line x1='\"+L+\"' y1='\"+ny.toFixed(1)+\"' x2='\"+(W-R)+\"' y2='\"+ny.toFixed(1)+\"' stroke='#8BA6CC' stroke-width='1.2' stroke-dasharray='2 3'/>\");}"
        "var n=hist.length,pts=[];"
        "for(var i=0;i<n;i++){var x=L+(pw*i)/(n-1),y=T+ph*(1-(hist[i][3]-mn)/(mx-mn));"
        "pts.push(x.toFixed(1)+','+y.toFixed(1));}"
        "var base=(T+ph).toFixed(1);"
        "o.push(\"<polygon points='\"+L+','+base+' '+pts.join(' ')+' '+(W-R)+','+base+\"' fill='rgba(52,211,153,0.14)'/>\");"
        "o.push(\"<polyline points='\"+pts.join(' ')+\"' fill='none' stroke='#34D399' stroke-width='2.2' stroke-linejoin='round'/>\");"
        "var ageMin=Math.max(1,Math.round((hist[n-1][0]-hist[0][0])/60));"
        "o.push(\"<text x='\"+L+\"' y='\"+(H-6)+\"' fill='#8BA6CC' font-size='9'>-\"+ageMin+\"m</text>\");"
        "o.push(\"<text x='\"+(W-R)+\"' y='\"+(H-6)+\"' fill='#8BA6CC' font-size='9' text-anchor='end'>now</text>\");"
        "$('ch_vin').innerHTML=o.join('');$('ch_vin_meta').textContent='nom '+(nom>0?Math.round(nom)+'V':'--');}"
        "function render(d){"
        "var u=d.ups,w=d.wifi,mq=d.mqtt,now=new Date().toLocaleTimeString();"
        "setPill('d_wifi','p_wifi',w.connected?'ok':'err',w.connected?('WiFi: '+w.ip+(w.rssi!==null?' ('+w.rssi+' dBm)':'')):'WiFi: Offline');"
        "setPill('d_mqtt','p_mqtt',!mq.enabled?'dim':(mq.connected?'ok':'err'),!mq.enabled?'MQTT: Disabled':(mq.connected?'MQTT: Connected':'MQTT: Offline'));"
        "setPill('d_usb','p_usb',d.usb.connected?'ok':'err',d.usb.connected?'UPS: Connected':'UPS: Disconnected');"
        "$('id_model').textContent=u.model||'--';$('id_mfg').textContent=u.manufacturer||'--';"
        "$('id_ser').textContent=u.serial||'--';$('id_fw').textContent=u.firmware||'--';"
        "$('id_chem').textContent=u.chemistry||'--';$('id_beep').textContent=u.beeper||'--';"
        "if(!d.valid){"
        "$('hero').className='hero st-off';$('hero_st').textContent='UPS DISCONNECTED';"
        "$('hero_sub').textContent='No valid HID telemetry · Updated '+now;"
        "drawBL(d.history);drawVin(d.history,0);return;}"
        "var hCls='st-ok',hTxt='ONLINE';"
        "if(u.overload){hCls='st-err';hTxt='OVERLOAD';}"
        "else if(u.low_battery){hCls='st-err';hTxt='LOW BATTERY';}"
        "else if(u.discharging){hCls='st-warn';hTxt='ON BATTERY';}"
        "else if(u.charging){hCls='st-warn';hTxt='CHARGING';}"
        "else if(!u.online){hCls='st-off';hTxt=u.status||'UNKNOWN';}"
        "$('hero').className='hero '+hCls;$('hero_st').textContent=hTxt;"
        "$('hero_sub').textContent=(u.model||'APC UPS')+' · '+(u.status||hTxt)+' · '+now;"
        "var bc=u.battery_charge>=50?'#34D399':(u.battery_charge>=20?'#FF9100':'#FF5A5F');"
        "setArc('g_bat_arc',u.battery_charge,bc);"
        "$('g_bat_val').textContent=Math.round(u.battery_charge)+'%';"
        "$('g_bat_sub').textContent=u.charging?'Charging':(u.discharging?'Discharging':(u.low_battery?'Low battery':'Healthy'));"
        "var lc=u.load_percent>=85?'#FF5A5F':(u.load_percent>=60?'#FF9100':'#38B6FF');"
        "setArc('g_load_arc',u.load_percent,lc);"
        "$('g_load_val').textContent=Math.round(u.load_percent)+'%';"
        "var estW=u.nominal_power>0?Math.round(u.nominal_power*u.load_percent/100):0;"
        "$('g_load_sub').textContent=u.nominal_power>0?(estW+' W / '+Math.round(u.nominal_power)+' W'):'Load level';"
        "$('k_rt').textContent=Math.round(u.battery_runtime/60)+' min';"
        "$('k_rt_s').textContent=Math.round(u.battery_runtime)+' s remaining';"
        "$('k_vin').textContent=Math.round(u.input_voltage)+' V';"
        "$('k_vin_s').textContent=(u.input_voltage_nominal>0?'Nom '+Math.round(u.input_voltage_nominal)+' V':'')+(u.transfer_low>0&&u.transfer_high>0?' ('+Math.round(u.transfer_low)+'-'+Math.round(u.transfer_high)+' V)':'');"
        "$('k_vb').textContent=u.battery_voltage.toFixed(1)+' V';"
        "$('k_vb_s').textContent=u.battery_voltage_nominal>0?('Nom '+u.battery_voltage_nominal.toFixed(1)+' V'):'Battery bus';"
        "if(u.nominal_power>0){$('k_p_lbl').textContent='Est. Power';$('k_p').textContent=estW+' W';$('k_p_s').textContent='of '+Math.round(u.nominal_power)+' W';}"
        "else{$('k_p_lbl').textContent='Beeper';$('k_p').textContent=u.beeper||'--';$('k_p_s').textContent='Alarm control';}"
        "drawBL(d.history);drawVin(d.history,u.input_voltage_nominal);"
        "var rows=[['Status',u.status],['Battery Charge',Math.round(u.battery_charge)+'%'],"
        "['Battery Voltage',u.battery_voltage.toFixed(2)+' V'],['Runtime',Math.round(u.battery_runtime)+' s'],"
        "['Input Voltage',u.input_voltage.toFixed(1)+' V'],['Load',Math.round(u.load_percent)+'%'],"
        "['Nominal Power',u.nominal_power>0?Math.round(u.nominal_power)+' W':'--'],"
        "['History Samples',(d.history?d.history.length:0)+' / 60']];"
        "$('det_body').innerHTML=rows.map(function(r){return '<tr><th>'+esc(r[0])+'</th><td class=\"val\">'+esc(r[1])+'</td></tr>';}).join('');}"
        "function fetchMetrics(){if(paused)return;"
        "fetch('/api/metrics').then(function(r){return r.json();}).then(render).catch(function(){});}"
        "function togglePause(){paused=!paused;$('btn_pause').textContent=paused?'Resume':'Pause';if(!paused)fetchMetrics();}"
        "fetchMetrics();pollTimer=setInterval(fetchMetrics,5000);"
        "</script>");

    httpd_resp_sendstr_chunk(req, "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* ═══════════════ GET /config — Configuration Page ═══════════════ */

static esp_err_t config_page_handler(httpd_req_t *req)
{
    set_no_cache(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    char buf[1536];

    send_page_header(req, "APC UPS Bridge", wifi_portal_active() ? "/" : "/config", false);

    /* Live status strip */
    httpd_resp_sendstr_chunk(req, "<div class='strip'>");
    {
        char ip_str[20] = {0};
        if (wifi_portal_active()) {
            char portal_esc[64];
            html_escape(portal_esc, wifi_portal_ssid(), sizeof(portal_esc));
            snprintf(buf, sizeof(buf),
                "<span class='pill'><span class='dot warn'></span>"
                "Setup Portal &middot; <code>%s</code> (" PORTAL_IP_STR ")</span>",
                portal_esc);
        } else if (wifi_get_ip_str(ip_str, sizeof(ip_str))) {
            snprintf(buf, sizeof(buf),
                "<span class='pill'><span class='dot ok'></span>"
                "WiFi &middot; <code>%s</code></span>",
                ip_str);
        } else {
            snprintf(buf, sizeof(buf),
                "<span class='pill'><span class='dot err'></span>WiFi Disconnected</span>");
        }
        httpd_resp_sendstr_chunk(req, buf);

        if (current_config->mqtt_url[0] == '\0') {
            httpd_resp_sendstr_chunk(req,
                "<span class='pill'><span class='dot dim'></span>MQTT Disabled</span>");
        } else if (mqtt_is_connected()) {
            httpd_resp_sendstr_chunk(req,
                "<span class='pill'><span class='dot ok'></span>MQTT Connected</span>");
        } else {
            httpd_resp_sendstr_chunk(req,
                "<span class='pill'><span class='dot err'></span>MQTT Disconnected</span>");
        }

        if (usb_ups_is_connected()) {
            httpd_resp_sendstr_chunk(req,
                "<span class='pill'><span class='dot ok'></span>UPS Connected</span>");
        } else {
            httpd_resp_sendstr_chunk(req,
                "<span class='pill'><span class='dot err'></span>UPS Disconnected</span>");
        }
    }
    httpd_resp_sendstr_chunk(req, "</div>");

    if (ota_pending_verify()) {
        httpd_resp_sendstr_chunk(req,
            "<div class='card alert-warn'>"
            "<h2 style='color:var(--orange2)'>OTA Verification Pending</h2>"
            "<p>New firmware just booted and is waiting ~15s to confirm health. "
            "Saving or flashing now is blocked to prevent an automatic rollback; "
            "reload this page in a few seconds.</p></div>");
    }

    httpd_resp_sendstr_chunk(req, "<form id='cfg_form' method='POST' action='/save'>");

    /* WiFi goes first: on a fresh board this is the only card that matters, and
       on the phone-sized portal anything below it needs scrolling to reach.

       Stored passwords are never sent back to the browser: this page is
       unauthenticated, so anything rendered here is readable by anyone on the
       LAN. A blank field on save means "keep the stored one" (see save_handler). */
    const bool is_portal = wifi_portal_active();
    {
        char ssid_esc[256];
        html_escape(ssid_esc, current_config->wifi_ssid, sizeof(ssid_esc));

        httpd_resp_sendstr_chunk(req, "<div class='card'><h2>WiFi</h2>");
        if (is_portal) {
            snprintf(buf, sizeof(buf),
                "<label for='ssid_sel'>Network (SSID)</label>"
                "<select id='ssid_sel'><option value=''>Loading scan...</option></select>"
                "<input type='text' id='ssid_manual' maxlength='32' placeholder='Network name' "
                    "style='display:none;margin-top:8px' autocapitalize='off' autocorrect='off' spellcheck='false'>"
                "<input type='hidden' name='wifi_ssid' id='ssid_hidden' value='%s'>",
                ssid_esc);
        } else {
            snprintf(buf, sizeof(buf),
                "<label for='ssid_manual'>Network (SSID)</label>"
                "<div class='row'>"
                    "<div style='flex:1;min-width:0'>"
                        "<select id='ssid_sel' style='display:none'></select>"
                        "<input type='text' id='ssid_manual' maxlength='32' placeholder='Network name' "
                            "value='%s' autocapitalize='off' autocorrect='off' spellcheck='false'>"
                    "</div>"
                    "<button type='button' id='btn_scan' class='btn-sec btn-sm' onclick='scanSta()'>Scan</button>"
                "</div>"
                "<input type='hidden' name='wifi_ssid' id='ssid_hidden' value='%s'>",
                ssid_esc, ssid_esc);
        }
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<label for='wifi_pass'>Password</label>"
            "<div class='row'>"
                "<input id='wifi_pass' name='wifi_pass' type='password' maxlength='63' "
                    "placeholder='%s' autocomplete='new-password'>"
                "<button type='button' class='btn-sec btn-sm' onclick=\"togglePass('wifi_pass',this)\">Show</button>"
            "</div>",
            current_config->wifi_pass[0] ? "unchanged, type to replace" : "(none set)");
        httpd_resp_sendstr_chunk(req, buf);

        if (current_config->wifi_pass[0] != '\0') {
            httpd_resp_sendstr_chunk(req,
                "<label class='chk'>"
                "<input type='checkbox' id='wifi_pass_clear' name='wifi_pass_clear' value='1'> "
                "Clear the saved password</label>");
        }
        httpd_resp_sendstr_chunk(req, "</div>");
    }

    /* In portal mode, /scan returns the pre-AP cache immediately without touching
       the radio. In STA mode, scanning only happens when the user clicks Scan.
       Options are built with createElement + textContent, never innerHTML — an
       SSID is whatever a stranger nearby chose to broadcast. */
    snprintf(buf, sizeof(buf),
        "<script>var isPortal=%s;", is_portal ? "true" : "false");
    httpd_resp_sendstr_chunk(req, buf);
    httpd_resp_sendstr_chunk(req,
        "var sel=document.getElementById('ssid_sel'),"
        "man=document.getElementById('ssid_manual'),"
        "hid=document.getElementById('ssid_hidden'),"
        "scanDone=false,usingList=false;"
        "function showManual(v){"
        "man.style.display='block';"
        "man.style.marginTop=(sel.style.display==='none')?'0':'8px';"
        "man.required=true;if(v!==undefined)man.value=v;}"
        "function hideManual(){man.style.display='none';man.required=false;man.value='';}"
        "function fillSel(d){"
        "sel.innerHTML='';var names=[];"
        "d.forEach(function(n){"
        "var s=(typeof n==='string')?n:n.s;if(!s)return;"
        "names.push(s);var lbl=s;"
        "if(typeof n==='object'&&n){"
        "if(typeof n.r==='number')lbl+=' ('+n.r+' dBm)';"
        "lbl+=n.o?' [open]':' [secured]';}"
        "var o=document.createElement('option');o.value=s;o.textContent=lbl;sel.appendChild(o);});"
        "var oo=document.createElement('option');oo.value='__other__';oo.textContent='Other network...';sel.appendChild(oo);"
        "return names;}"
        "sel.onchange=function(){if(this.value==='__other__')showManual('');else hideManual();};"
        "document.getElementById('cfg_form').addEventListener('submit',function(e){"
        "if(isPortal){if(scanDone)hid.value=(sel.value==='__other__')?man.value:sel.value;}"
        "else{hid.value=(usingList&&sel.value!=='__other__')?sel.value:man.value;}"
        "if(!hid.value||!hid.value.trim()){"
        "e.preventDefault();alert('Please select or enter a WiFi network name (SSID).');"
        "if(isPortal&&!scanDone)sel.focus();"
        "else if((isPortal||usingList)&&sel.value!=='__other__')sel.focus();"
        "else man.focus();}});"
        "function scanSta(){"
        "var b=document.getElementById('btn_scan'),"
        "cur=usingList?(sel.value==='__other__'?man.value:sel.value):man.value;"
        "b.disabled=true;b.textContent='Scanning...';"
        "fetch('/scan?refresh=1').then(function(r){return r.json();}).then(function(d){"
        "var names=fillSel(d);sel.style.display='block';usingList=true;"
        "if(!names.length){sel.value='__other__';showManual(cur);}"
        "else if(cur&&names.indexOf(cur)>=0){sel.value=cur;hideManual();}"
        "else if(cur){sel.value='__other__';showManual(cur);}"
        "else{sel.selectedIndex=0;hideManual();}"
        "b.disabled=false;b.textContent='Scan';"
        "}).catch(function(){b.disabled=false;b.textContent='Scan';alert('WiFi scan failed.');});}"
        "if(isPortal){"
        "fetch('/scan').then(function(r){return r.json();}).then(function(d){"
        "var names=fillSel(d);scanDone=true;"
        "if(!names.length){sel.value='__other__';showManual(hid.value);return;}"
        "sel.selectedIndex=0;hideManual();"
        "if(hid.value&&names.indexOf(hid.value)>=0){sel.value=hid.value;hideManual();}"
        "else if(hid.value){sel.value='__other__';showManual(hid.value);}"
        "}).catch(function(){fillSel([]);scanDone=true;sel.value='__other__';showManual(hid.value);});"
        "}else{man.required=true;}"
        "</script>");

    /* MQTT & Publish Interval */
    {
        char url_esc[512], user_esc[256];
        html_escape(url_esc,  current_config->mqtt_url,  sizeof(url_esc));
        html_escape(user_esc, current_config->mqtt_user, sizeof(user_esc));

        httpd_resp_sendstr_chunk(req, "<div class='card'><h2>MQTT &amp; Telemetry</h2>");
        snprintf(buf, sizeof(buf),
            "<label for='mqtt_url'>Broker URL</label>"
            "<input id='mqtt_url' name='mqtt_url' maxlength='127' placeholder='mqtt://192.168.1.100' "
                "autocapitalize='off' autocorrect='off' spellcheck='false' value='%s'>"
            "<small class='hint'>Example: <code>mqtt://192.168.1.100</code> or "
                "<code>mqtts://host:8883</code>. Leave blank to disable MQTT.</small>",
            url_esc);
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<label for='mqtt_user'>Username</label>"
            "<input id='mqtt_user' name='mqtt_user' maxlength='63' autocapitalize='off' autocorrect='off' "
                "spellcheck='false' value='%s'>"
            "<label for='mqtt_pass'>Password</label>"
            "<div class='row'>"
                "<input id='mqtt_pass' name='mqtt_pass' type='password' maxlength='63' "
                    "placeholder='%s' autocomplete='new-password'>"
                "<button type='button' class='btn-sec btn-sm' onclick=\"togglePass('mqtt_pass',this)\">Show</button>"
            "</div>",
            user_esc,
            current_config->mqtt_pass[0] ? "unchanged, type to replace" : "(none set)");
        httpd_resp_sendstr_chunk(req, buf);

        if (current_config->mqtt_pass[0] != '\0') {
            httpd_resp_sendstr_chunk(req,
                "<label class='chk'>"
                "<input type='checkbox' id='mqtt_pass_clear' name='mqtt_pass_clear' value='1'> "
                "Clear the saved password</label>");
        }

        snprintf(buf, sizeof(buf),
            "<label for='interval'>Publish Interval (seconds)</label>"
            "<input id='interval' name='interval' type='number' min='5' max='300' value='%lu'>"
            "<small class='hint'>How often UPS telemetry is published to MQTT (5–300 s).</small>"
            "</div>",
            (unsigned long)(current_config->publish_interval_ms / 1000));
        httpd_resp_sendstr_chunk(req, buf);
    }

    httpd_resp_sendstr_chunk(req,
        "<script>"
        "function togglePass(id,btn){"
        "var p=document.getElementById(id);if(!p)return;"
        "if(p.type==='password'){p.type='text';btn.textContent='Hide';}"
        "else{p.type='password';btn.textContent='Show';}}"
        "function bindPassClear(pid,cid){"
        "var p=document.getElementById(pid),c=document.getElementById(cid);"
        "if(!p||!c)return;"
        "c.onchange=function(){if(c.checked){p.value='';p.disabled=true;}else p.disabled=false;};"
        "p.oninput=function(){if(p.value)c.checked=false;};}"
        "bindPassClear('wifi_pass','wifi_pass_clear');"
        "bindPassClear('mqtt_pass','mqtt_pass_clear');"
        "</script>");

    /* Device Identity. Below WiFi and MQTT because both defaults are derived from
       the MAC and work untouched — this is the card you only visit on purpose. */
    {
        uint8_t mac[6] = {0};
        esp_efuse_mac_get_default(mac);
        char mac_colon[20], mac_hex[16], def_name[16], def_host[64], init_host[64];
        snprintf(mac_colon, sizeof(mac_colon), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        snprintf(mac_hex, sizeof(mac_hex), "%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        mdns_default_friendly_name(def_name, sizeof(def_name));
        mdns_sanitize_hostname(def_host, sizeof(def_host), def_name);
        mdns_resolve_hostname(init_host, sizeof(init_host),
                              current_config->mdns_hostname, current_config->device_name);

        char name_esc[384], slug_esc[64], mdns_esc[128];
        html_escape(name_esc, current_config->device_name, sizeof(name_esc));
        html_escape(slug_esc, current_config->device_slug, sizeof(slug_esc));
        html_escape(mdns_esc, current_config->mdns_hostname, sizeof(mdns_esc));
        const char *init_id = slug_esc[0] ? slug_esc : mac_hex;

        snprintf(buf, sizeof(buf),
            "<div class='card'><h2>Device Identity &amp; mDNS</h2>"
            "<label for='device_name'>Friendly Name</label>"
            "<input id='device_name' name='device_name' maxlength='63' placeholder='%s' value='%s'>"
            "<label for='device_slug'>Device ID Slug</label>"
            "<input id='device_slug' name='device_slug' maxlength='23' placeholder='(MAC: %s)' "
                "autocapitalize='off' autocorrect='off' spellcheck='false' value='%s'>"
            "<small class='hint'>MAC: <code>%s</code> &middot; MQTT Device ID: "
                "<code id='id_preview'>apc_ups_%s</code><br>"
                "Allowed: a-z, 0-9, _ and -. Leave blank to use the MAC address. "
                "Changing this creates a new Home Assistant device.</small>",
            def_name, name_esc, mac_hex, slug_esc, mac_colon, init_id);
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<input type='hidden' name='mdns_present' value='1'>"
            "<label class='chk' style='margin-top:14px'>"
            "<input type='checkbox' id='mdns_enabled' name='mdns_enabled' value='1'%s> "
            "Enable mDNS (<code>.local</code> address)</label>"
            "<label for='mdns_hostname'>mDNS Hostname (optional)</label>"
            "<input id='mdns_hostname' name='mdns_hostname' maxlength='63' placeholder='%s' "
                "autocapitalize='off' autocorrect='off' spellcheck='false' value='%s'>"
            "<small class='hint'>URL: <code id='mdns_preview'>%s</code><br>"
                "Defaults to the normalized Friendly Name (lowercase, no spaces, a-z/0-9/- only) "
                "or <code>%s</code> if empty.</small>"
            "</div>",
            current_config->mdns_enabled ? " checked" : "",
            def_host, mdns_esc,
            current_config->mdns_enabled ? init_host : "Disabled",
            def_host);
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<script>var macHex='%s',defHost='%s';", mac_hex, def_host);
        httpd_resp_sendstr_chunk(req, buf);
        httpd_resp_sendstr_chunk(req,
            "var slugIn=document.getElementById('device_slug'),idPrev=document.getElementById('id_preview');"
            "var nameIn=document.getElementById('device_name'),mdnsEn=document.getElementById('mdns_enabled'),"
            "mdnsIn=document.getElementById('mdns_hostname'),mdnsPrev=document.getElementById('mdns_preview');"
            "function normHost(s){return (s||'').toLowerCase().replace(/[^a-z0-9-]/g,'').replace(/^-+|-+$/g,'').slice(0,63);}"
            "function updateIdPreview(){"
            "var s=slugIn.value.toLowerCase().replace(/[^a-z0-9_-]/g,'').slice(0,23);"
            "idPrev.textContent='apc_ups_'+(s||macHex);}"
            "function updateMdnsPreview(){"
            "var en=mdnsEn.checked;mdnsIn.disabled=!en;"
            "var h=normHost(mdnsIn.value)||normHost(nameIn.value)||defHost;"
            "mdnsIn.placeholder=normHost(nameIn.value)||defHost;"
            "mdnsPrev.textContent=en?('http://'+h+'.local/'):'Disabled';}"
            "slugIn.oninput=updateIdPreview;nameIn.oninput=updateMdnsPreview;"
            "mdnsIn.oninput=updateMdnsPreview;mdnsEn.onchange=updateMdnsPreview;"
            "updateIdPreview();updateMdnsPreview();</script>");
    }

    /* Status LED (stored in NVS so one firmware binary works on any ESP32-S3 board) */
    const char *cur_mode = !current_config->led_enabled ? "off"
                         : (current_config->led_ws2812 ? "ws2812"
                         : (current_config->led_active_low ? "gpio_low" : "gpio_high"));
    snprintf(buf, sizeof(buf),
        "<div class='card'><h2>Status LED</h2>"
        "<label for='led_preset'>Board Preset</label>"
        "<select id='led_preset'>"
            "<option value='48:ws2812'>GPIO 48 — WS2812 (S3 N16R8 / N8R8 / SuperMini)</option>"
            "<option value='38:ws2812'>GPIO 38 — WS2812 (DevKitC v1.1)</option>"
            "<option value='21:ws2812'>GPIO 21 — WS2812 (ESP32-S3-Zero)</option>"
            "<option value='off'>Disabled</option>"
            "<option value='custom'>Custom...</option>"
        "</select>"
        "<label for='led_mode'>Driver Mode</label>"
        "<select name='led_mode' id='led_mode'>"
            "<option value='ws2812'%s>WS2812 RGB</option>"
            "<option value='gpio_high'%s>Plain GPIO (active high)</option>"
            "<option value='gpio_low'%s>Plain GPIO (active low)</option>"
            "<option value='off'%s>Disabled</option>"
        "</select>"
        "<label for='led_gpio'>GPIO Pin</label>"
        "<div class='row'>"
            "<input name='led_gpio' id='led_gpio' type='number' min='1' max='48' value='%d'>"
            "<button type='button' id='btn_led_test' class='btn-sec btn-sm' onclick='testLed()'>Test LED (3s)</button>"
        "</div>"
        "<small id='led_test_stat' class='hint'></small>"
        "<small class='hint'>Reserved pins rejected: 0, 3, 19-20 (USB), 26-37 (Flash/PSRAM), 43-46.</small>"
        "</div>",
        strcmp(cur_mode, "ws2812")    == 0 ? " selected" : "",
        strcmp(cur_mode, "gpio_high") == 0 ? " selected" : "",
        strcmp(cur_mode, "gpio_low")  == 0 ? " selected" : "",
        strcmp(cur_mode, "off")       == 0 ? " selected" : "",
        (int)current_config->led_gpio);
    httpd_resp_sendstr_chunk(req, buf);

    httpd_resp_sendstr_chunk(req,
        "<script>"
        "var lp=document.getElementById('led_preset'),"
        "lm=document.getElementById('led_mode'),"
        "lg=document.getElementById('led_gpio'),"
        "btnTest=document.getElementById('btn_led_test'),"
        "ledStat=document.getElementById('led_test_stat'),"
        "ledTimer=null;"
        "function isSafePin(p){"
        "if(isNaN(p)||p<1||p>48)return false;"
        "if(p===3||p===19||p===20||(p>=26&&p<=37)||(p>=43&&p<=46))return false;"
        "return true;}"
        "function checkLedPin(){"
        "if(lm.value==='off'){lg.setCustomValidity('');return;}"
        "var p=/^\\d+$/.test(lg.value)?parseInt(lg.value,10):NaN;"
        "lg.setCustomValidity(isSafePin(p)?'':'GPIO pin must be 1-48 and not reserved (0, 3, 19-20, 26-37, 43-46).');}"
        "function syncLedPreset(){"
        "if(lm.value==='off'){lp.value='off';lg.disabled=true;btnTest.disabled=true;checkLedPin();return;}"
        "lg.disabled=false;btnTest.disabled=false;"
        "var k=lg.value+':'+lm.value;"
        "lp.value=(k==='48:ws2812'||k==='38:ws2812'||k==='21:ws2812')?k:'custom';"
        "checkLedPin();}"
        "lp.onchange=function(){"
        "if(this.value==='off'){lm.value='off';lg.disabled=true;btnTest.disabled=true;checkLedPin();}"
        "else if(this.value==='custom'){"
        "if(lm.value==='off')lm.value='ws2812';"
        "lg.disabled=false;btnTest.disabled=false;checkLedPin();lg.focus();lg.select();"
        "}else{"
        "var p=this.value.split(':');lg.value=p[0];lm.value=p[1];lg.disabled=false;btnTest.disabled=false;checkLedPin();}"
        "};"
        "lm.onchange=syncLedPreset;"
        "lg.oninput=syncLedPreset;"
        "syncLedPreset();"
        "function testLed(){"
        "if(lm.value==='off')return;"
        "checkLedPin();if(!lg.checkValidity()){lg.reportValidity();return;}"
        "var p=parseInt(lg.value,10),ws=(lm.value==='ws2812')?1:0,al=(lm.value==='gpio_low')?1:0;"
        "if(ledTimer){clearTimeout(ledTimer);ledTimer=null;}"
        "ledStat.className='hint';ledStat.textContent='Testing GPIO '+p+'...';"
        "fetch('/led?gpio='+p+'&ws='+ws+'&actlow='+al+'&r=255&g=106&b=0',{method:'POST'})"
        ".then(function(r){return r.text().then(function(t){return {ok:r.ok,t:t};});})"
        ".then(function(o){"
        "if(!o.ok){ledStat.className='hint offline';ledStat.textContent='Test failed: '+o.t;return;}"
        "ledStat.className='hint online';ledStat.textContent='LED lit on GPIO '+p+' (3s test) — check the board!';"
        "ledTimer=setTimeout(function(){"
        "fetch('/led?restore=1',{method:'POST'}).then(function(){"
        "ledStat.className='hint';ledStat.textContent='Test complete (saved LED restored).';"
        "}).catch(function(){});},3000);"
        "}).catch(function(e){ledStat.className='hint offline';ledStat.textContent='Test failed: '+e;});}"
        "</script>");

    snprintf(buf, sizeof(buf),
        "<details class='adv'>"
        "<summary>Advanced Options</summary>"
        "<input type='hidden' name='wifi_ps_present' value='1'>"
        "<label class='chk'>"
        "<input type='checkbox' id='wifi_ps_none' name='wifi_ps_none' value='1'%s> "
        "Disable WiFi power save (lower latency, ~40–80 mA higher draw)"
        "</label>"
        "<small class='hint'>Keep unchecked inside a UPS enclosure to reduce heat and draw. "
        "Power save is automatically lifted during OTA uploads.</small>"
        "</details>"
        "<button type='submit'>Save &amp; Reboot</button></form>",
        current_config->wifi_ps_none ? " checked" : "");
    httpd_resp_sendstr_chunk(req, buf);

    /* Firmware Update (OTA over HTTP) — its own action, outside the config form */
    {
        const esp_partition_t *running = esp_ota_get_running_partition();
        const esp_partition_t *update  = esp_ota_get_next_update_partition(NULL);
        unsigned long max_ota_bytes    = update ? (unsigned long)update->size : 0UL;
        bool pending = ota_pending_verify();

        snprintf(buf, sizeof(buf),
            "<div class='card'><h2>Firmware Update</h2>"
            "<p>Running: <span class='val'>v" HMS_ESP_APC_VERSION "</span> "
            "<span class='ver'>%s%s</span></p>"
            "<label for='fw'>Select OTA Firmware (.bin)</label>"
            "<input type='file' id='fw' accept='.bin'>"
            "<button type='button' id='btn_ota' class='btn-accent' onclick='doOta()'>Upload &amp; Flash</button>"
            "<div class='pbar' id='otabar' style='display:none'><div class='pfill' id='otafill'></div></div>"
            "<p id='otastat' class='hint'></p>"
            "<small class='hint'>Upload <code>*-ota.bin</code> only — do <b>not</b> upload "
            "<code>*-factory.bin</code> (max ~%lu KB).</small></div>"
            "<script>var maxOtaSize=%lu;</script>",
            running ? running->label : "?",
            pending ? " - pending verify" : "",
            max_ota_bytes / 1024UL,
            max_ota_bytes);
        httpd_resp_sendstr_chunk(req, buf);
    }

    httpd_resp_sendstr_chunk(req,
        "<script>"
        "function doOta(){"
        "var inp=document.getElementById('fw'),f=inp.files[0];"
        "if(!f){alert('Pick a *-ota.bin file first.');return;}"
        "var s=document.getElementById('otastat'),"
        "bar=document.getElementById('otabar'),"
        "fill=document.getElementById('otafill'),"
        "btn=document.getElementById('btn_ota');"
        "if(/(factory|merged)/i.test(f.name)){"
        "s.className='hint offline';"
        "s.textContent='Blocked: \"'+f.name+'\" looks like a factory/merged image. Select the *-ota.bin file instead.';"
        "return;}"
        "if(maxOtaSize>0&&f.size>maxOtaSize){"
        "s.className='hint offline';"
        "s.textContent='File too large ('+Math.round(f.size/1024)+' KB > '+Math.round(maxOtaSize/1024)+' KB partition).';"
        "return;}"
        "btn.disabled=true;inp.disabled=true;"
        "bar.style.display='block';fill.style.width='0%';"
        "s.className='hint';s.textContent='Uploading '+f.name+' ('+Math.round(f.size/1024)+' KB)... do not power off.';"
        "var x=new XMLHttpRequest();"
        "x.open('POST','/ota',true);"
        "x.upload.onprogress=function(e){"
        "if(e.lengthComputable&&e.total>0){"
        "var pct=Math.round((e.loaded*100)/e.total);"
        "fill.style.width=pct+'%';"
        "s.textContent='Uploading '+pct+'% ('+Math.round(e.loaded/1024)+' / '+Math.round(e.total/1024)+' KB)... do not power off.';}};"
        "x.onload=function(){"
        "if(x.status>=200&&x.status<300){"
        "fill.style.width='100%';s.className='hint online';"
        "s.textContent=(x.responseText||'OK, firmware flashed.')+' Rebooting — reloading in ~20s...';"
        "setTimeout(function(){location.reload();},20000);"
        "}else{"
        "btn.disabled=false;inp.disabled=false;s.className='hint offline';"
        "s.textContent='Failed ('+x.status+'): '+(x.responseText||'Unknown error');}};"
        "x.onerror=function(){btn.disabled=false;inp.disabled=false;s.className='hint offline';s.textContent='Upload failed (network error).';};"
        "x.onabort=function(){btn.disabled=false;inp.disabled=false;s.className='hint offline';s.textContent='Upload aborted.';};"
        "x.send(f);}"
        "</script>");

    httpd_resp_sendstr_chunk(req,
        "<div class='card'><h2>System Maintenance</h2>"
        "<p class='hint' style='margin-top:0'>Restart the bridge without changing settings, "
        "or erase all saved WiFi, MQTT, identity, and LED configuration from NVS.</p>"
        "<div class='sys-row'>"
        "<form method='POST' action='/reboot' onsubmit=\"return confirm('Reboot the bridge now? (Takes ~20s including boot delay.)')\">"
        "<button type='submit' class='btn-sec'>Reboot Device</button></form>"
        "<form method='POST' action='/reset' onsubmit='return confirmReset()'>"
        "<input type='hidden' name='confirm' value='1'>"
        "<button type='submit' class='btn-danger'>Factory Reset</button></form>"
        "</div></div>"
        "<script>"
        "function confirmReset(){"
        "if(!confirm('Erase ALL saved WiFi, MQTT, Device Identity, and LED settings from NVS?'))return false;"
        "return confirm('Confirm Factory Reset: the device will reboot into the open APC-XXXX setup portal.');}"
        "</script>");

    httpd_resp_sendstr_chunk(req, "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t root_handler(httpd_req_t *req)
{
    if (wifi_portal_active()) {
        return config_page_handler(req);
    }
    return dashboard_handler(req);
}

/* ═══════════════ GET /scan — nearby networks, JSON ═══════════════ */

/* Hands back the cached scan JSON in portal mode; in STA mode ?refresh=1 runs
   a live scan first. */
static esp_err_t scan_handler(httpd_req_t *req)
{
    set_no_cache(req);

    char q[64] = {0};
    char v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "refresh", v, sizeof(v)) == ESP_OK &&
        strcmp(v, "1") == 0 && !wifi_portal_active()) {
        wifi_scan_now();
    }

    char *json = malloc(2048);
    if (!json) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, wifi_scan_json(), HTTPD_RESP_USE_STRLEN);
    }
    wifi_scan_json_copy(json, 2048);
    httpd_resp_set_type(req, "application/json");
    esp_err_t rc = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return rc;
}

/* ═══════════════ POST /ota — Firmware Update (esp_ota) ═══════════════ */

/* 4KB matches the flash sector size and the proven cpapdash-push-c3 loop. */
#define OTA_CHUNK 4096

static esp_err_t ota_post_handler_inner(httpd_req_t *req)
{
    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        ESP_LOGE(TAG, "OTA: no update partition (single-app layout?)");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA: writing to partition '%s' (size %lu), incoming %d bytes",
             update->label, (unsigned long)update->size, req->content_len);

    if (req->content_len <= 0 || (size_t)req->content_len > update->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad image size");
        return ESP_FAIL;
    }

    /* OTA_WITH_SEQUENTIAL_WRITES, not the image size and definitely not
       OTA_SIZE_UNKNOWN. Both of those erase up front — the whole 0x1E0000
       partition for OTA_SIZE_UNKNOWN, or the image's worth for a real size —
       and the httpd worker sits in that erase consuming nothing off the socket.
       The client does not see a stall, it sees a connection that accepts a
       buffer's worth and then dies, which is why this looked like "the upload
       stops at ~138KB" from the far end on every board and every attempt.

       Passing the true size was supposed to fix that (v1.14.3) by erasing less.
       It only shrank the window: at ~1046KB the app had grown enough for the
       up-front erase to kill the transfer again, and every board in the fleet
       failed identically on v1.16.0.

       Sequential mode erases each sector immediately before it is written, so
       there is no long blocking erase anywhere — the cost is spread across the
       whole upload, a sector at a time, between recv calls. It requires writes
       to arrive in one continuous forward sequence, which is exactly what the
       loop below does. */
    esp_ota_handle_t ota = 0;
    esp_err_t err = esp_ota_begin(update, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA: esp_ota_begin failed: %s", esp_err_to_name(err));
        if (err == ESP_ERR_OTA_ROLLBACK_INVALID_STATE) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                "Firmware pending verification, retry in 15s");
        } else {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_begin failed");
        }
        return ESP_FAIL;
    }

    char *buf = malloc(OTA_CHUNK);
    if (!buf) {
        esp_ota_abort(ota);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    /* Progress every 128KB. Without it a failed OTA left nothing behind: the log
       ring is 80 lines and the HID chatter overwrites it within ~10s, so by the
       time anyone fetched /status the whole attempt was gone. Eight lines per
       upload is cheap and says how far it got. */
    const int total = req->content_len;
    int remaining = total, next_mark = 128 * 1024;
    int timeouts = 0;
    int64_t t0 = esp_timer_get_time();

    while (remaining > 0) {
        int r = httpd_req_recv(req, buf, remaining < OTA_CHUNK ? remaining : OTA_CHUNK);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            ESP_LOGE(TAG, "OTA: recv timed out repeatedly after %d of %d bytes",
                     total - remaining, total);
            free(buf);
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive timeout");
            return ESP_FAIL;
        }
        timeouts = 0;
        if (r <= 0) {
            ESP_LOGE(TAG, "OTA: recv error (%d) after %d of %d bytes",
                     r, total - remaining, total);
            free(buf);
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive error");
            return ESP_FAIL;
        }
        esp_err_t werr = esp_ota_write(ota, buf, r);
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "OTA: esp_ota_write failed at %d of %d: %s",
                     total - remaining, total, esp_err_to_name(werr));
            free(buf);
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota_write failed");
            return ESP_FAIL;
        }
        remaining -= r;

        int done = total - remaining;
        if (done >= next_mark || remaining == 0) {
            int secs = (int)((esp_timer_get_time() - t0) / 1000000);
            ESP_LOGI(TAG, "OTA: %d/%d bytes (%d%%) after %ds",
                     done, total, total ? (int)((int64_t)done * 100 / total) : 0, secs);
            next_mark += 128 * 1024;
        }
    }
    free(buf);

    err = esp_ota_end(ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA: esp_ota_end failed: %s (bad/corrupt image)", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid image");
        return ESP_FAIL;
    }

    err = esp_ota_set_boot_partition(update);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA: set_boot_partition failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set_boot failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA: success, booting '%s' on restart", update->label);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "OK, firmware flashed.");

    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

/* ═══════════════ GET /status — Metrics + Logs ═══════════════ */

static esp_err_t status_handler(httpd_req_t *req)
{
    set_no_cache(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    char buf[1536];

    send_page_header(req, "APC UPS Logs", "/status", false);

    /* UPS Metrics */
    ups_metrics_t m;
    apc_hid_get_metrics_snapshot(&m);

    httpd_resp_sendstr_chunk(req,
        "<div class='card'><h2>UPS Metrics</h2><table>");

    if (m.valid) {
        char status_esc[128], beeper_esc[48];
        html_escape(status_esc, m.status_string, sizeof(status_esc));
        html_escape(beeper_esc, m.beeper_status, sizeof(beeper_esc));

        snprintf(buf, sizeof(buf),
            "<tr><th>Status</th><td class='val %s'>%s</td></tr>"
            "<tr><th>Battery Charge</th><td class='val'>%.0f%%</td></tr>"
            "<tr><th>Battery Voltage</th><td class='val'>%.1f V</td></tr>"
            "<tr><th>Battery Runtime</th><td class='val'>%.0f s (%.1f min)</td></tr>",
            m.status.online ? "online" : "offline",
            status_esc,
            m.battery_charge,
            m.battery_voltage,
            m.battery_runtime, m.battery_runtime / 60.0f);
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<tr><th>Input Voltage</th><td class='val'>%.0f V</td></tr>"
            "<tr><th>Load</th><td class='val'>%.0f%%</td></tr>",
            m.input_voltage, m.load_percent);
        httpd_resp_sendstr_chunk(req, buf);

        if (m.nominal_power > 0) {
            snprintf(buf, sizeof(buf),
                "<tr><th>Nominal Power</th><td class='val'>%.0f W</td></tr>",
                m.nominal_power);
            httpd_resp_sendstr_chunk(req, buf);
        }
        if (m.input_voltage_nominal > 0) {
            snprintf(buf, sizeof(buf),
                "<tr><th>Nominal Input</th><td class='val'>%.0f V</td></tr>",
                m.input_voltage_nominal);
            httpd_resp_sendstr_chunk(req, buf);
        }
        if (strlen(m.beeper_status) > 0) {
            snprintf(buf, sizeof(buf),
                "<tr><th>Beeper</th><td class='val'>%s</td></tr>",
                beeper_esc);
            httpd_resp_sendstr_chunk(req, buf);
        }
    } else {
        httpd_resp_sendstr_chunk(req,
            "<tr><td colspan='2'>No valid UPS data available</td></tr>");
    }

    httpd_resp_sendstr_chunk(req, "</table></div>");

    /* Connection Info */
    {
        char ssid_esc[256], url_esc[512], led_esc[192], fw_info[96];
        html_escape(ssid_esc, current_config->wifi_ssid, sizeof(ssid_esc));
        html_escape(url_esc,  current_config->mqtt_url,  sizeof(url_esc));
        html_escape(led_esc,  led_status_info(),         sizeof(led_esc));

        const esp_partition_t *running = esp_ota_get_running_partition();
        bool pending = ota_pending_verify();
        snprintf(fw_info, sizeof(fw_info), "v" HMS_ESP_APC_VERSION " (%s%s)",
                 running ? running->label : "?",
                 pending ? " - pending verify" : "");

        httpd_resp_sendstr_chunk(req, "<div class='card'><h2>Connection</h2><table>");
        snprintf(buf, sizeof(buf),
            "<tr><th>Firmware</th><td class='val'>%s</td></tr>", fw_info);
        httpd_resp_sendstr_chunk(req, buf);

        char ip_str[20] = {0};
        int rssi = 0;
        if (wifi_portal_active()) {
            char portal_esc[64];
            html_escape(portal_esc, wifi_portal_ssid(), sizeof(portal_esc));
            snprintf(buf, sizeof(buf),
                "<tr><th>WiFi</th><td class='val'>Portal %s (" PORTAL_IP_STR ")</td></tr>",
                portal_esc);
        } else if (wifi_get_ip_str(ip_str, sizeof(ip_str))) {
            if (wifi_get_rssi(&rssi)) {
                snprintf(buf, sizeof(buf),
                    "<tr><th>WiFi</th><td class='val online'>%s (%d dBm) &middot; %s</td></tr>",
                    ssid_esc, rssi, ip_str);
            } else {
                snprintf(buf, sizeof(buf),
                    "<tr><th>WiFi</th><td class='val online'>%s &middot; %s</td></tr>",
                    ssid_esc, ip_str);
            }
        } else {
            snprintf(buf, sizeof(buf),
                "<tr><th>WiFi</th><td class='val offline'>%s (Disconnected)</td></tr>",
                ssid_esc[0] ? ssid_esc : "(unconfigured)");
        }
        httpd_resp_sendstr_chunk(req, buf);

        if (current_config->mqtt_url[0] == '\0') {
            snprintf(buf, sizeof(buf),
                "<tr><th>MQTT Broker</th><td class='muted'>Disabled</td></tr>");
        } else if (mqtt_is_connected()) {
            snprintf(buf, sizeof(buf),
                "<tr><th>MQTT Broker</th><td class='val online'>%s &mdash; Connected</td></tr>",
                url_esc);
        } else {
            snprintf(buf, sizeof(buf),
                "<tr><th>MQTT Broker</th><td class='val offline'>%s &mdash; Disconnected</td></tr>",
                url_esc);
        }
        httpd_resp_sendstr_chunk(req, buf);

        if (current_config->mdns_enabled) {
            char mhost[64];
            mdns_resolve_hostname(mhost, sizeof(mhost),
                                  current_config->mdns_hostname, current_config->device_name);
            snprintf(buf, sizeof(buf),
                "<tr><th>mDNS Address</th><td class='val'><a href='http://%s.local/'>http://%s.local/</a></td></tr>",
                mhost, mhost);
        } else {
            snprintf(buf, sizeof(buf),
                "<tr><th>mDNS Address</th><td class='val'>Disabled</td></tr>");
        }
        httpd_resp_sendstr_chunk(req, buf);

        snprintf(buf, sizeof(buf),
            "<tr><th>USB UPS</th><td class='val %s'>%s</td></tr>"
            "<tr><th>Status LED</th><td class='val'>%s</td></tr>"
            "<tr><th>WiFi Power Save</th><td class='val'>%s</td></tr>"
            "<tr><th>Publish Interval</th><td class='val'>%lu s</td></tr>"
            "</table></div>",
            usb_ups_is_connected() ? "online" : "offline",
            usb_ups_is_connected() ? "Connected" : "Disconnected",
            led_esc,
            current_config->wifi_ps_none ? "Disabled (max throughput)" : "Min Modem (OTA boost)",
            (unsigned long)(current_config->publish_interval_ms / 1000));
        httpd_resp_sendstr_chunk(req, buf);
    }

    /* Serial Logs */
    httpd_resp_sendstr_chunk(req,
        "<div class='card'><div class='hdr-row' style='margin-bottom:10px;border-bottom:1px solid var(--line);padding-bottom:8px'>"
        "<h2 style='margin:0;border:none;padding:0'>Serial Logs</h2>"
        "<div class='log-bar' style='margin:0'>"
        "<label class='chk'><input type='checkbox' id='log_auto' checked> Auto-scroll</label>"
        "<button type='button' id='btn_log_pause' class='btn-sec btn-sm' onclick='toggleLogPause()'>Pause</button>"
        "</div></div><pre id='logs'>");

    if (log_mutex && xSemaphoreTake(log_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        int start = (log_count < LOG_RING_SIZE) ? 0 : log_write_idx;
        int count = (log_count < LOG_RING_SIZE) ? log_count : LOG_RING_SIZE;

        for (int i = 0; i < count; i++) {
            int idx = (start + i) % LOG_RING_SIZE;
            char escaped[420];
            html_escape(escaped, log_ring[idx], sizeof(escaped));
            httpd_resp_sendstr_chunk(req, escaped);
            httpd_resp_sendstr_chunk(req, "\n");
        }
        xSemaphoreGive(log_mutex);
    }

    httpd_resp_sendstr_chunk(req,
        "</pre></div>"
        "<script>"
        "var l=document.getElementById('logs'),lp=false;"
        "l.scrollTop=l.scrollHeight;"
        "function toggleLogPause(){"
        "lp=!lp;document.getElementById('btn_log_pause').textContent=lp?'Resume':'Pause';"
        "if(!lp)pollLogs();}"
        "function pollLogs(){if(lp)return;"
        "fetch('/api/logs').then(function(r){return r.json();}).then(function(lines){"
        "l.textContent=lines.join('\\n')+'\\n';"
        "if(document.getElementById('log_auto').checked)l.scrollTop=l.scrollHeight;"
        "}).catch(function(){});}"
        "setInterval(pollLogs,5000);"
        "</script>"
        "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* ═══════════════ GET /hid — Raw HID Capture (plain text) ═══════════════ */

/* Diagnostics for flag decoding. The parser assigns meanings to bit positions
 * that were never read off the device, so a wrong flag looks exactly like bad
 * data. This dumps what actually came over the wire: the report descriptor
 * (the device's own definition of every bit) and the last raw bytes of every
 * report ID seen. Plain text so it can be curl'd and diffed. */
static esp_err_t hid_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    char line[256];

    /* Identify whatever is plugged in, even when it is not a UPS. A device that
     * enumerates as HID but declares no Power Device page is almost always a
     * USB-to-serial bridge (Cypress 0665:5161 and friends) speaking Megatec/Q1
     * ASCII, which nothing in this firmware can decode. Saying so here is what
     * lets an unknown UPS be identified without a NUT box. */
    uint16_t vid = 0, pid = 0;
    bool is_power_device = false;
    usb_ups_attached_ids(&vid, &pid, &is_power_device);

    if (vid == 0 && pid == 0) {
        /* Nothing plugged in is a different statement from "the thing plugged
         * in is not a UPS", and conflating them sent us chasing a phantom
         * regression once already. */
        snprintf(line, sizeof(line),
                 "# ATTACHED DEVICE\n(nothing attached to the USB host port)\n\n");
    } else {
        snprintf(line, sizeof(line),
                 "# ATTACHED DEVICE\nvid:pid       = %04X:%04X\npower device  = %s\n\n",
                 vid, pid,
                 is_power_device ? "yes (declares HID Usage Page 0x84)"
                                 : "no (not a HID Power Device Class UPS)");
    }
    httpd_resp_sendstr_chunk(req, line);

    static uint8_t desc[HID_DBG_DESC_MAX];
    size_t desc_len = hid_debug_copy_descriptor(desc, sizeof(desc));

    snprintf(line, sizeof(line), "# HID REPORT DESCRIPTOR (%u bytes)\n", (unsigned)desc_len);
    httpd_resp_sendstr_chunk(req, line);

    if (desc_len == 0) {
        httpd_resp_sendstr_chunk(req, "(not captured: UPS not enumerated, or the "
                                      "device STALLed GET_DESCRIPTOR)\n");
    } else {
        for (size_t i = 0; i < desc_len; i += 16) {
            int w = snprintf(line, sizeof(line), "%04X  ", (unsigned)i);
            int pos = (w > 0 && w < (int)sizeof(line)) ? w : (int)sizeof(line) - 1;
            for (size_t j = 0; j < 16 && i + j < desc_len && pos < (int)sizeof(line) - 4; j++) {
                w = snprintf(line + pos, sizeof(line) - (size_t)pos, "%02X ", desc[i + j]);
                if (w > 0) {
                    int rem = (int)sizeof(line) - pos - 1;
                    pos += (w < rem) ? w : rem;
                }
            }
            snprintf(line + pos, sizeof(line) - (size_t)pos, "\n");
            httpd_resp_sendstr_chunk(req, line);
        }
    }

    httpd_resp_sendstr_chunk(req,
        "\n# RAW REPORTS (last payload per report ID)\n"
        "# src=INT: pushed by the UPS on the interrupt endpoint\n"
        "# src=FEAT: returned by GET_REPORT(Feature)\n"
        "# chg=1 means the last payload differed from the one before it\n"
        "#  id  src   n  count      age_s  chg  bytes\n");

    static hid_dbg_report_t snap[HID_DBG_MAX_REPORTS];
    int n = hid_debug_get_reports(snap, HID_DBG_MAX_REPORTS);
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    for (int i = 0; i < n; i++) {
        const hid_dbg_report_t *r = &snap[i];
        int w = snprintf(line, sizeof(line), "  %02X  %-4s  %2u  %6u  %9.1f    %d  ",
                         r->report_id,
                         r->src == HID_DBG_SRC_INTERRUPT ? "INT" : "FEAT",
                         r->len, (unsigned)r->count,
                         (now_ms - r->last_seen_ms) / 1000.0f,
                         r->changed ? 1 : 0);
        int pos = (w > 0 && w < (int)sizeof(line)) ? w : (int)sizeof(line) - 1;
        for (int j = 0; j < r->len && pos < (int)sizeof(line) - 4; j++) {
            w = snprintf(line + pos, sizeof(line) - (size_t)pos, "%02X ", r->data[j]);
            if (w > 0) {
                int rem = (int)sizeof(line) - pos - 1;
                pos += (w < rem) ? w : rem;
            }
        }
        snprintf(line + pos, sizeof(line) - (size_t)pos, "\n");
        httpd_resp_sendstr_chunk(req, line);
    }

    if (n == 0) {
        httpd_resp_sendstr_chunk(req, "(no reports seen yet)\n");
    }

    /* ── The descriptor, parsed ──────────────────────────────────────────
     * Every field the device declares, with the bit position it declared.
     * This is the ground truth the hand-written parser was guessing at. */
    const hid_pdc_map_t *pdc = usb_ups_pdc_map();
    if (pdc == NULL) {
        httpd_resp_sendstr_chunk(req,
            "\n# PARSED FIELDS\n(report descriptor not parsed; generic decode inactive)\n");
    } else {
        snprintf(line, sizeof(line),
                 "\n# PARSED FIELDS (%d%s)\n"
                 "#  id  type  bit  sz  exp  usage path -> mapped name\n",
                 pdc->count, pdc->truncated ? ", TRUNCATED" : "");
        httpd_resp_sendstr_chunk(req, line);

        for (int i = 0; i < pdc->count; i++) {
            const hid_pdc_field_t *f = &pdc->fields[i];
            char path[128];
            hid_pdc_format_path(f, path, sizeof(path));
            const char *mapped = ups_map_field_name(f);

            snprintf(line, sizeof(line), "  %02X  %-4s  %3u  %2u  %3d  %s%s%s\n",
                     f->report_id,
                     f->report_type == HID_PDC_FEATURE ? "FEAT" :
                     f->report_type == HID_PDC_INPUT   ? "IN"   : "OUT",
                     f->bit_offset, f->bit_size, f->unit_exponent,
                     path,
                     mapped ? " -> " : "",
                     mapped ? mapped : "");
            httpd_resp_sendstr_chunk(req, line);
        }
    }

    /* What the parser made of it, so a wrong bit shows up next to its cause. */
    ups_metrics_t m;
    apc_hid_get_metrics_snapshot(&m);

    /* ── Shadow decode ───────────────────────────────────────────────────
     * The descriptor-driven decode next to the hand-written one. MQTT still
     * publishes the hand-written column; these two agreeing on a live board is
     * the gate for switching that over. Any row marked DIFF is the whole
     * reason this section exists. */
    const ups_metrics_t *g = usb_ups_generic_metrics();
    if (g == NULL) {
        httpd_resp_sendstr_chunk(req, "\n# SHADOW DECODE\n(generic decode inactive)\n");
    } else {
        httpd_resp_sendstr_chunk(req,
            "\n# SHADOW DECODE  (hand-written | descriptor-driven)\n"
            "# MQTT publishes the hand-written column while shadow mode is on.\n");

        struct { const char *name; float a; float b; float tol; } cmp[] = {
            { "battery_charge",   m.battery_charge,   g->battery_charge,   0.5f },
            { "battery_runtime",  m.battery_runtime,  g->battery_runtime,  1.0f },
            { "battery_voltage",  m.battery_voltage,  g->battery_voltage,  0.05f },
            { "input_voltage",    m.input_voltage,    g->input_voltage,    0.5f },
            { "load_percent",     m.load_percent,     g->load_percent,     0.5f },
            { "nominal_power",    m.nominal_power,    g->nominal_power,    0.5f },
        };
        for (unsigned i = 0; i < sizeof(cmp) / sizeof(cmp[0]); i++) {
            float d = cmp[i].a - cmp[i].b;
            if (d < 0) d = -d;
            snprintf(line, sizeof(line), "  %-18s %10.2f | %10.2f  %s\n",
                     cmp[i].name, (double)cmp[i].a, (double)cmp[i].b,
                     (d <= cmp[i].tol) ? "ok" : "DIFF");
            httpd_resp_sendstr_chunk(req, line);
        }

        struct { const char *name; bool a; bool b; } flags[] = {
            { "online",          m.status.online,          g->status.online },
            { "charging",        m.status.charging,        g->status.charging },
            { "discharging",     m.status.discharging,     g->status.discharging },
            { "low_battery",     m.status.low_battery,     g->status.low_battery },
            { "overload",        m.status.overload,        g->status.overload },
            { "replace_battery", m.status.replace_battery, g->status.replace_battery },
        };
        for (unsigned i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
            snprintf(line, sizeof(line), "  %-18s %10d | %10d  %s\n",
                     flags[i].name, flags[i].a ? 1 : 0, flags[i].b ? 1 : 0,
                     (flags[i].a == flags[i].b) ? "ok" : "DIFF");
            httpd_resp_sendstr_chunk(req, line);
        }
    }

    char ident[384];
    snprintf(ident, sizeof(ident),
             "\n# IDENTITY (USB string descriptors, not the report descriptor)\n"
             "manufacturer = %s\nmodel        = %s\nserial       = %s\n"
             "firmware     = %s\nchemistry    = %s\n",
             m.ups_manufacturer, m.ups_model, m.ups_serial,
             m.firmware_version, m.battery_type);
    httpd_resp_sendstr_chunk(req, ident);
    snprintf(line, sizeof(line),
             "\n# DECODED\nstatus=%s charge=%.0f%% runtime=%.0fs "
             "low_charge_thr=%.0f%% low_runtime_thr=%.0fs\n"
             "flags: OL=%d DISCHRG=%d CHRG=%d LB=%d OVER=%d RB=%d BOOST=%d TRIM=%d\n",
             m.status_string, m.battery_charge, m.battery_runtime,
             m.low_battery_charge_threshold, m.low_battery_runtime_threshold,
             m.status.online, m.status.discharging, m.status.charging,
             m.status.low_battery, m.status.overload, m.status.replace_battery,
             m.status.boost, m.status.trim);
    httpd_resp_sendstr_chunk(req, line);

    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* ═══════════════ POST /save — Save Config & Reboot ═══════════════ */

#define SAVE_MAX_BODY 2048

static bool check_same_origin(httpd_req_t *req)
{
    char origin[160] = {0};
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (err == ESP_ERR_NOT_FOUND) {
        return true;
    }
    if (err != ESP_OK || origin[0] == '\0' || strcasecmp(origin, "null") == 0) {
        return false;
    }

    const char *scheme_end = strstr(origin, "://");
    if (!scheme_end) return false;
    const char *orig_host = scheme_end + 3;
    const char *slash = strchr(orig_host, '/');
    size_t orig_len = slash ? (size_t)(slash - orig_host) : strlen(orig_host);
    if (orig_len == 0) return false;

    char host[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || host[0] == '\0') {
        return false;
    }
    return (strlen(host) == orig_len && strncasecmp(orig_host, host, orig_len) == 0);
}

static esp_err_t reject_cross_origin_text(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "Cross-origin request blocked");
    return ESP_OK;
}

static esp_err_t send_save_error(httpd_req_t *req, const char *status, const char *msg)
{
    char msg_esc[512];
    html_escape(msg_esc, msg, sizeof(msg_esc));

    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_page_header(req, "Configuration Error", NULL, false);
    httpd_resp_sendstr_chunk(req,
        "<div class='card alert-err'><h2>Request Rejected</h2>"
        "<p class='offline'>");
    httpd_resp_sendstr_chunk(req, msg_esc);
    httpd_resp_sendstr_chunk(req,
        "</p><p><a href='javascript:history.back()'>&larr; Back to form</a> | "
        "<a href='/'>Reload Config</a></p>"
        "</div></body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static void send_reboot_page(httpd_req_t *req, const char *title, const char *lead_msg,
                             bool wifi_changed, const char *new_ssid)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_page_header(req, title, "/", false);
    httpd_resp_sendstr_chunk(req, "<div class='card'><h2>Rebooting Device</h2><p>");
    httpd_resp_sendstr_chunk(req, lead_msg);
    httpd_resp_sendstr_chunk(req, "</p>");

    if (wifi_changed && new_ssid != NULL && new_ssid[0] != '\0') {
        char ssid_esc[256];
        char msgbuf[512];
        html_escape(ssid_esc, new_ssid, sizeof(ssid_esc));
        snprintf(msgbuf, sizeof(msgbuf),
            "<p>Reconnect to WiFi <code>%s</code> and open the bridge IP address in ~20 seconds.</p>"
            "</div></body></html>",
            ssid_esc);
        httpd_resp_sendstr_chunk(req, msgbuf);
    } else if (wifi_portal_active()) {
        char portal_esc[64];
        char msgbuf[384];
        html_escape(portal_esc, wifi_portal_ssid(), sizeof(portal_esc));
        snprintf(msgbuf, sizeof(msgbuf),
            "<p>Stay connected to <code>%s</code> and <a href='/'>reload</a> in ~20 seconds.</p>"
            "</div></body></html>",
            portal_esc);
        httpd_resp_sendstr_chunk(req, msgbuf);
    } else {
        httpd_resp_sendstr_chunk(req,
            "<p>Reloading automatically in <strong id='cd'>20</strong>s "
            "(<a href='/'>reload now</a>).</p></div>"
            "<script>var s=20,e=document.getElementById('cd');"
            "setInterval(function(){if(--s<=0)location.href='/';else e.textContent=s;},1000);</script>"
            "</body></html>");
    }
    httpd_resp_sendstr_chunk(req, NULL);
}

static bool apply_password_field(const char *body, const char *pass_key, const char *clear_key,
                                 char *dst, size_t dst_size, const char *label,
                                 char *val, size_t val_size, char *err_buf, size_t err_buf_size)
{
    char clear_val[16];
    bool has_clear = (get_form_value(body, clear_key, clear_val, sizeof(clear_val)) &&
                      strcmp(clear_val, "1") == 0);
    bool has_pass  = (get_form_value(body, pass_key, val, val_size) && val[0] != '\0');

    if (has_clear && has_pass) {
        snprintf(err_buf, err_buf_size, "Cannot simultaneously clear and set the %s password.", label);
        return false;
    }
    if (has_clear) {
        dst[0] = '\0';
    } else if (has_pass) {
        if (strlen(val) >= dst_size) {
            snprintf(err_buf, err_buf_size, "%s password is too long (max %u characters).",
                     label, (unsigned)(dst_size - 1));
            return false;
        }
        strlcpy(dst, val, dst_size);
    }
    return true;
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (!check_same_origin(req)) {
        httpd_resp_set_hdr(req, "Connection", "close");
        return send_save_error(req, "403 Forbidden", "Cross-origin request blocked.");
    }
    if (ota_pending_verify()) {
        ESP_LOGW(TAG, "Save blocked: OTA verification pending");
        return send_save_error(req, "409 Conflict",
            "Firmware is pending OTA verification (~15s after boot). "
            "Wait a few seconds and try saving again so the new firmware is not rolled back.");
    }
    if (req->content_len <= 0) {
        return send_save_error(req, "400 Bad Request", "No configuration data received.");
    }
    if (req->content_len >= SAVE_MAX_BODY) {
        return send_save_error(req, "400 Bad Request", "Form data is too large.");
    }

    char *body = malloc((size_t)req->content_len + 1);
    if (!body) {
        return send_save_error(req, "500 Internal Server Error",
                               "Out of memory while saving configuration.");
    }

    int received = 0;
    int timeouts = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            free(body);
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Receive timeout");
            return ESP_FAIL;
        }
        timeouts = 0;
        if (r <= 0) {
            free(body);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Receive failed");
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';

    app_config_t new_config = *current_config;
    char val[160];
    char err_buf[160];
    const char *err_status = "400 Bad Request";
    const char *err_msg = NULL;

    if (get_form_value(body, "wifi_ssid", val, sizeof(val))) {
        if (is_blank(val)) {
            err_msg = "WiFi SSID cannot be empty.";
            goto validation_error;
        }
        if (strlen(val) > 32) {
            err_msg = "WiFi SSID must be at most 32 bytes.";
            goto validation_error;
        }
        strlcpy(new_config.wifi_ssid, val, sizeof(new_config.wifi_ssid));
        new_config.provisioned = true;
    } else if (new_config.wifi_ssid[0] == '\0') {
        err_msg = "WiFi SSID is required.";
        goto validation_error;
    }

    /* Password fields render empty (never disclosed), so an empty submission
       means "leave it alone". Only a non-empty value overwrites the stored one,
       and the explicit checkbox is the only way to erase one. */
    if (!apply_password_field(body, "wifi_pass", "wifi_pass_clear",
                              new_config.wifi_pass, sizeof(new_config.wifi_pass), "WiFi",
                              val, sizeof(val), err_buf, sizeof(err_buf))) {
        err_msg = err_buf;
        goto validation_error;
    }

    if (get_form_value(body, "mqtt_url", val, sizeof(val))) {
        trim_whitespace(val);
        if (strlen(val) >= sizeof(new_config.mqtt_url)) {
            err_msg = "MQTT Broker URL is too long (max 127 characters).";
            goto validation_error;
        }
        if (!mqtt_url_is_valid(val)) {
            err_msg = "Invalid MQTT Broker URL. Use mqtt://host[:port] (or mqtts://), or leave blank to disable MQTT.";
            goto validation_error;
        }
        strlcpy(new_config.mqtt_url, val, sizeof(new_config.mqtt_url));
    }

    if (get_form_value(body, "mqtt_user", val, sizeof(val))) {
        trim_whitespace(val);
        if (strlen(val) >= sizeof(new_config.mqtt_user)) {
            err_msg = "MQTT username is too long (max 63 characters).";
            goto validation_error;
        }
        strlcpy(new_config.mqtt_user, val, sizeof(new_config.mqtt_user));
    }

    if (!apply_password_field(body, "mqtt_pass", "mqtt_pass_clear",
                              new_config.mqtt_pass, sizeof(new_config.mqtt_pass), "MQTT",
                              val, sizeof(val), err_buf, sizeof(err_buf))) {
        err_msg = err_buf;
        goto validation_error;
    }

    if (get_form_value(body, "interval", val, sizeof(val))) {
        trim_whitespace(val);
        char *endptr = NULL;
        long secs = strtol(val, &endptr, 10);
        if (val[0] == '\0' || *endptr != '\0' || secs < 5 || secs > 300) {
            err_msg = "Publish interval must be between 5 and 300 seconds.";
            goto validation_error;
        }
        new_config.publish_interval_ms = (uint32_t)secs * 1000;
    }

    if (get_form_value(body, "device_slug", val, sizeof(val))) {
        trim_whitespace(val);
        sanitize_slug(new_config.device_slug, val, 24);
    }

    if (get_form_value(body, "device_name", val, sizeof(val))) {
        trim_whitespace(val);
        sanitize_name(new_config.device_name, val, sizeof(new_config.device_name));
    }

    if (get_form_value(body, "mdns_present", val, sizeof(val))) {
        new_config.mdns_enabled = (get_form_value(body, "mdns_enabled", val, sizeof(val)) &&
                                   strcmp(val, "1") == 0);
    } else if (get_form_value(body, "mdns_enabled", val, sizeof(val))) {
        new_config.mdns_enabled = (strcmp(val, "1") == 0);
    }

    if (get_form_value(body, "mdns_hostname", val, sizeof(val))) {
        trim_whitespace(val);
        mdns_sanitize_hostname(new_config.mdns_hostname, sizeof(new_config.mdns_hostname), val);
    }

    if (get_form_value(body, "led_mode", val, sizeof(val))) {
        trim_whitespace(val);
        if (strcmp(val, "off") == 0) {
            new_config.led_enabled = false;
        } else if (strcmp(val, "ws2812") == 0) {
            new_config.led_enabled = true;
            new_config.led_ws2812 = true;
            new_config.led_active_low = false;
        } else if (strcmp(val, "gpio_high") == 0) {
            new_config.led_enabled = true;
            new_config.led_ws2812 = false;
            new_config.led_active_low = false;
        } else if (strcmp(val, "gpio_low") == 0) {
            new_config.led_enabled = true;
            new_config.led_ws2812 = false;
            new_config.led_active_low = true;
        } else {
            err_msg = "Invalid Status LED driver mode.";
            goto validation_error;
        }
    }

    if (get_form_value(body, "led_gpio", val, sizeof(val))) {
        trim_whitespace(val);
        char *endptr = NULL;
        long g = strtol(val, &endptr, 10);
        if (val[0] == '\0' || *endptr != '\0' || g < 1 || g > 48 || !led_status_pin_is_safe((int)g)) {
            if (new_config.led_enabled) {
                err_msg = "Invalid or reserved LED GPIO pin (allowed 1-48, excluding 0, 3, 19-20, 26-37, 43-46).";
                goto validation_error;
            }
        } else {
            new_config.led_gpio = (int8_t)g;
        }
    }

    if (new_config.led_enabled && (new_config.led_gpio < 1 || !led_status_pin_is_safe(new_config.led_gpio))) {
        err_msg = "Invalid or reserved LED GPIO pin (allowed 1-48, excluding 0, 3, 19-20, 26-37, 43-46).";
        goto validation_error;
    }

    if (get_form_value(body, "wifi_ps_present", val, sizeof(val))) {
        new_config.wifi_ps_none = (get_form_value(body, "wifi_ps_none", val, sizeof(val)) &&
                                   strcmp(val, "1") == 0);
    } else if (get_form_value(body, "wifi_ps_none", val, sizeof(val))) {
        new_config.wifi_ps_none = (strcmp(val, "1") == 0);
    }

    esp_err_t err = config_save(&new_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save config to NVS: %s", esp_err_to_name(err));
        err_status = "500 Internal Server Error";
        err_msg = "Failed to save configuration to NVS.";
        goto validation_error;
    }

    bool wifi_changed = wifi_portal_active() ||
                        (strcmp(current_config->wifi_ssid, new_config.wifi_ssid) != 0);

    *current_config = new_config;
    free(body);

    ESP_LOGI(TAG, "Config saved to NVS, rebooting...");

    send_reboot_page(req, "Configuration Saved",
                     "Configuration saved to NVS. The bridge is restarting (includes a 10s USB flash window).",
                     wifi_changed, new_config.wifi_ssid);

    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();

    return ESP_OK;

validation_error:
    free(body);
    return send_save_error(req, err_status, err_msg);
}

/* Lift WiFi power save for the upload, then restore it. Wrapping rather than
 * restoring at each of the inner handler's several exit paths, which is easy to
 * get wrong. On success the inner handler reboots, so the restore is skipped;
 * that is fine because a reboot re-applies the configured mode anyway. */
static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (!check_same_origin(req)) {
        return reject_cross_origin_text(req);
    }
    wifi_power_save_boost(true);
    esp_err_t rc = ota_post_handler_inner(req);
    wifi_power_save_boost(false);
    return rc;
}

/* ═══════════════ POST /reboot & POST /reset ═══════════════ */

static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (!check_same_origin(req)) {
        httpd_resp_set_hdr(req, "Connection", "close");
        return send_save_error(req, "403 Forbidden", "Cross-origin request blocked.");
    }
    if (ota_pending_verify()) {
        return send_save_error(req, "409 Conflict",
            "Firmware is pending OTA verification (~15s after boot). "
            "Wait a few seconds and try rebooting again so the new firmware is not rolled back.");
    }

    ESP_LOGI(TAG, "Reboot requested via Web UI");
    send_reboot_page(req, "Rebooting",
                     "Rebooting device without changing saved settings (includes a 10s USB flash window).",
                     false, NULL);

    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t factory_reset_handler(httpd_req_t *req)
{
    if (!check_same_origin(req)) {
        httpd_resp_set_hdr(req, "Connection", "close");
        return send_save_error(req, "403 Forbidden", "Cross-origin request blocked.");
    }
    if (ota_pending_verify()) {
        return send_save_error(req, "409 Conflict",
            "Firmware is pending OTA verification (~15s after boot). "
            "Wait a few seconds and try resetting again so the new firmware is not rolled back.");
    }

    char body[128];
    if (req->content_len <= 0 || req->content_len >= (int)sizeof(body)) {
        return send_save_error(req, "400 Bad Request", "Missing factory reset confirmation.");
    }

    int received = 0, timeouts = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts <= 3) continue;
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Receive timeout");
            return ESP_FAIL;
        }
        timeouts = 0;
        if (r <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Receive failed");
            return ESP_FAIL;
        }
        received += r;
    }
    body[received] = '\0';

    char val[16];
    if (!get_form_value(body, "confirm", val, sizeof(val)) || strcmp(val, "1") != 0) {
        return send_save_error(req, "400 Bad Request", "Missing factory reset confirmation.");
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open("config", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_erase_all(nvs);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Factory reset failed: %s", esp_err_to_name(err));
        return send_save_error(req, "500 Internal Server Error",
                               "Failed to erase configuration from NVS.");
    }

    current_config->wifi_ssid[0] = '\0';
    current_config->wifi_pass[0] = '\0';
    current_config->mqtt_url[0]  = '\0';
    current_config->mqtt_user[0] = '\0';
    current_config->mqtt_pass[0] = '\0';
    current_config->device_slug[0] = '\0';
    current_config->device_name[0] = '\0';
    current_config->mdns_enabled = true;
    current_config->mdns_hostname[0] = '\0';
    current_config->provisioned = false;

    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    char portal_ap[32], msgbuf[384];
    snprintf(portal_ap, sizeof(portal_ap), "APC-%02X%02X", mac[4], mac[5]);

    ESP_LOGW(TAG, "Factory reset complete, rebooting into portal \"%s\"", portal_ap);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    send_page_header(req, "Factory Reset Complete", NULL, false);
    snprintf(msgbuf, sizeof(msgbuf),
        "<div class='card alert-warn'><h2>Factory Reset Complete</h2>"
        "<p>All saved configuration has been erased from NVS. The bridge is rebooting into setup portal mode.</p>"
        "<p>In ~20 seconds, join the open WiFi network <code>%s</code> and browse to "
        "<code>http://" PORTAL_IP_STR "/</code>.</p></div></body></html>",
        portal_ap);
    httpd_resp_sendstr_chunk(req, msgbuf);
    httpd_resp_sendstr_chunk(req, NULL);

    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
    return ESP_OK;
}

/* ═══════════════ LED Probe ═══════════════ */

/* GET  /led                               report current binding (read-only)
 * POST /led?gpio=48&ws=1&r=255&g=0&b=0    rebind and/or hold a colour
 * POST /led?auto=1                        resume the status pattern and reset swept pins
 * POST /led?restore=1                     restore saved LED configuration */
static esp_err_t led_status_get_handler(httpd_req_t *req)
{
    set_no_cache(req);
    char out[192];
    snprintf(out, sizeof(out), "%s\n", led_status_info());
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t led_probe_post_handler(httpd_req_t *req)
{
    if (!check_same_origin(req)) {
        return reject_cross_origin_text(req);
    }
    set_no_cache(req);
    char q[128] = {0};
    char v[16];
    bool acted = false;

    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "restore", v, sizeof(v)) == ESP_OK && strcmp(v, "1") == 0) {
            esp_err_t err = led_status_apply(current_config->led_enabled,
                                             current_config->led_gpio,
                                             current_config->led_ws2812,
                                             current_config->led_active_low);
            char out[192];
            snprintf(out, sizeof(out), "%s  [restored]\n", led_status_info());
            if (err != ESP_OK) {
                httpd_resp_set_status(req, "500 Internal Server Error");
            }
            httpd_resp_set_type(req, "text/plain");
            return httpd_resp_sendstr(req, out);
        }

        int gpio = -1;
        bool ws = true;
        bool actlow = current_config->led_active_low;

        if (httpd_query_key_value(q, "ws", v, sizeof(v)) == ESP_OK) ws = (atoi(v) != 0);
        if (httpd_query_key_value(q, "actlow", v, sizeof(v)) == ESP_OK) actlow = (atoi(v) != 0);

        if (httpd_query_key_value(q, "gpio", v, sizeof(v)) == ESP_OK) {
            gpio = atoi(v);
            esp_err_t err = led_status_reinit_ex(gpio, ws, actlow);
            if (err != ESP_OK) {
                httpd_resp_set_status(req, "400 Bad Request");
                httpd_resp_set_type(req, "text/plain");
                return httpd_resp_sendstr(req, led_status_info());
            }
            acted = true;
        }

        /* Binary-search an unknown indicator LED: /led?from=1&to=18&level=1 */
        if (httpd_query_key_value(q, "from", v, sizeof(v)) == ESP_OK) {
            int from = atoi(v), to = from, level = 1;
            if (httpd_query_key_value(q, "to", v, sizeof(v)) == ESP_OK)    to = atoi(v);
            if (httpd_query_key_value(q, "level", v, sizeof(v)) == ESP_OK) level = atoi(v);
            httpd_resp_set_type(req, "text/plain");
            return httpd_resp_sendstr(req, led_status_sweep(from, to, level));
        }

        if (httpd_query_key_value(q, "auto", v, sizeof(v)) == ESP_OK) {
            led_status_auto();
            acted = true;
        } else {
            int r = 0, g = 0, b = 0;
            bool have = false;
            if (httpd_query_key_value(q, "r", v, sizeof(v)) == ESP_OK) { r = atoi(v); have = true; }
            if (httpd_query_key_value(q, "g", v, sizeof(v)) == ESP_OK) { g = atoi(v); have = true; }
            if (httpd_query_key_value(q, "b", v, sizeof(v)) == ESP_OK) { b = atoi(v); have = true; }
            if (have) {
                led_status_test((uint8_t)r, (uint8_t)g, (uint8_t)b);
                acted = true;
            }
        }
    }

    char out[192];
    snprintf(out, sizeof(out), "%s%s\n", led_status_info(), acted ? "  [applied]" : "");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, out);
}

/* ═══════════════ Captive-Portal Redirect ═══════════════ */

/* Any unmatched GET while the portal is up bounces to the config page. iOS and
 * Android decide "this network needs sign-in" from exactly this 302. */
static esp_err_t redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" PORTAL_IP_STR "/");
    return httpd_resp_send(req, NULL, 0);
}

/* ═══════════════ Server Start ═══════════════ */

static httpd_handle_t server = NULL;

esp_err_t http_server_start(app_config_t *config)
{
    current_config = config;

    /* Start log capture */
    log_mutex = xSemaphoreCreateMutex();
    if (log_mutex) {
        original_vprintf_fn = esp_log_set_vprintf(capture_vprintf);
        ESP_LOGI(TAG, "Log capture enabled (%d lines)", LOG_RING_SIZE);
    }

    httpd_config_t httpd_config = HTTPD_DEFAULT_CONFIG();
    httpd_config.stack_size = 8192;
    /* Ten real routes plus the portal-mode catch-all. Leave headroom: exceeding
       this makes httpd_register_uri_handler() fail at start-up, and the only
       symptom is one route quietly 404ing. */
    httpd_config.max_uri_handlers = 16;
    /* Generous socket timeouts, in seconds. A full OTA image is about 1MB and
       the upload competes with the USB host and MQTT tasks, so throughput can
       fall well below what a LAN transfer suggests. Anything tighter than this
       aborts large uploads part way through. */
    httpd_config.recv_wait_timeout = 300;
    httpd_config.send_wait_timeout = 300;
    /* One stalled socket must not be able to hold the only worker forever.
       Purging the least-recently-used connection keeps the UI reachable. */
    httpd_config.lru_purge_enable = true;
    /* Needed for the wildcard captive-portal catch-all below. */
    httpd_config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&server, &httpd_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t root_uri    = { .uri = "/",            .method = HTTP_GET,  .handler = root_handler           };
    const httpd_uri_t cfg_uri     = { .uri = "/config",      .method = HTTP_GET,  .handler = config_page_handler    };
    const httpd_uri_t status_uri  = { .uri = "/status",      .method = HTTP_GET,  .handler = status_handler         };
    const httpd_uri_t api_m_uri   = { .uri = "/api/metrics", .method = HTTP_GET,  .handler = api_metrics_handler    };
    const httpd_uri_t api_l_uri   = { .uri = "/api/logs",    .method = HTTP_GET,  .handler = api_logs_handler       };
    const httpd_uri_t save_uri    = { .uri = "/save",        .method = HTTP_POST, .handler = save_handler           };
    const httpd_uri_t ota_uri     = { .uri = "/ota",         .method = HTTP_POST, .handler = ota_post_handler       };
    const httpd_uri_t led_get_uri = { .uri = "/led",         .method = HTTP_GET,  .handler = led_status_get_handler };
    const httpd_uri_t led_pst_uri = { .uri = "/led",         .method = HTTP_POST, .handler = led_probe_post_handler };
    const httpd_uri_t reboot_uri  = { .uri = "/reboot",      .method = HTTP_POST, .handler = reboot_handler         };
    const httpd_uri_t reset_uri   = { .uri = "/reset",       .method = HTTP_POST, .handler = factory_reset_handler  };
    const httpd_uri_t hid_uri     = { .uri = "/hid",         .method = HTTP_GET,  .handler = hid_handler            };
    const httpd_uri_t scan_uri    = { .uri = "/scan",        .method = HTTP_GET,  .handler = scan_handler           };

    httpd_register_uri_handler(server, &root_uri);
    httpd_register_uri_handler(server, &cfg_uri);
    httpd_register_uri_handler(server, &status_uri);
    httpd_register_uri_handler(server, &api_m_uri);
    httpd_register_uri_handler(server, &api_l_uri);
    httpd_register_uri_handler(server, &hid_uri);
    httpd_register_uri_handler(server, &save_uri);
    httpd_register_uri_handler(server, &ota_uri);
    httpd_register_uri_handler(server, &led_get_uri);
    httpd_register_uri_handler(server, &led_pst_uri);
    httpd_register_uri_handler(server, &reboot_uri);
    httpd_register_uri_handler(server, &reset_uri);
    httpd_register_uri_handler(server, &scan_uri);

    /* Captive-portal catch-all, registered LAST so the real routes win, and only
     * in portal mode — in STA mode a stray URL must 404, not bounce to 192.168.4.1.
     * Phones probe well-known URLs (captive.apple.com, /generate_204); the 302 is
     * what makes the sign-in sheet pop up. */
    if (wifi_portal_active()) {
        const httpd_uri_t catch_uri = { .uri = "/*", .method = HTTP_GET, .handler = redirect_handler };
        httpd_register_uri_handler(server, &catch_uri);
        ESP_LOGI(TAG, "Captive-portal catch-all registered (302 -> http://%s/)", PORTAL_IP_STR);
    }

    ESP_LOGI(TAG, "HTTP server started on port %d", httpd_config.server_port);
    return ESP_OK;
}
