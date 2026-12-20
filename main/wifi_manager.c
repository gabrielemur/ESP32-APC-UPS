#include "wifi_manager.h"
#include "dns_hijack.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "lwip/ip_addr.h"
#include "lwip/inet.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "wifi_manager";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t s_wifi_event_group;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif  = NULL;
static SemaphoreHandle_t s_scan_mutex = NULL;
static char  stored_ssid[64]    = {0};
static char  s_portal_ssid[32]  = {0};
static int   s_retry_num        = 0;
static bool  s_portal_active    = false;
static bool  s_initialized      = false;

/* Once the board has joined the network, a lost connection is never given up
 * on. The boot-time retry limit exists to fall back to the portal when the
 * saved network is wrong; applied to an outage after a working connection it
 * left the board off the network for good: a router reboot outlasted the ten
 * back-to-back retries and every board stayed dark until power-cycled. So after
 * the first IP, reconnects run forever, spaced out by a timer (never from the
 * event handler itself), 1 s doubling to a 60 s ceiling. */
#define WIFI_BACKOFF_MIN_MS      1000
#define WIFI_BACKOFF_MAX_MS     60000
#define WIFI_BOOT_RETRY_DELAY_MS 2000
static bool               s_ever_connected = false;
static uint32_t           s_backoff_ms     = 0;
static esp_timer_handle_t s_retry_timer    = NULL;
static volatile int       s_portal_clients = 0;

#ifdef CONFIG_WIFI_PS_NONE
static bool               s_ps_none        = true;
#else
static bool               s_ps_none        = false;
#endif

static void retry_timer_cb(void *arg)
{
    (void) arg;
    if (!s_portal_active) esp_wifi_connect();
}

/* Defined below, next to the scan cache it fills. Called by wifi_start_portal()
 * while still in STA-only mode, before the AP is brought up. */
static esp_err_t do_scan_and_cache(void);

static const char *wifi_disconnect_reason_str(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE:              return "AUTH_EXPIRE";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:   return "4WAY_HANDSHAKE_TIMEOUT (check password)";
        case WIFI_REASON_BEACON_TIMEOUT:           return "BEACON_TIMEOUT";
        case WIFI_REASON_NO_AP_FOUND:              return "NO_AP_FOUND (2.4GHz only / channel / hidden?)";
        case WIFI_REASON_AUTH_FAIL:                return "AUTH_FAIL (check password/WPA3)";
        case WIFI_REASON_ASSOC_FAIL:               return "ASSOC_FAIL";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:        return "HANDSHAKE_TIMEOUT (check password)";
        case WIFI_REASON_CONNECTION_FAIL:          return "CONNECTION_FAIL";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
            return "NO_COMPATIBLE_SECURITY (WPA3/PMF mismatch)";
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "AUTHMODE_THRESHOLD";
        default:                                   return "OTHER";
    }
}

static void event_handler(void* arg, esp_event_base_t event_base,
                         int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disc =
            (const wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0;
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        /* Once the portal is up we stop hammering the STA interface. */
        if (s_portal_active) return;

        if (s_ever_connected) {
            s_backoff_ms = s_backoff_ms ? s_backoff_ms * 2 : WIFI_BACKOFF_MIN_MS;
            if (s_backoff_ms > WIFI_BACKOFF_MAX_MS) s_backoff_ms = WIFI_BACKOFF_MAX_MS;
            ESP_LOGW(TAG, "WiFi lost (reason=%u: %s), reconnecting in %lu s",
                     (unsigned)reason, wifi_disconnect_reason_str(reason),
                     (unsigned long) (s_backoff_ms / 1000));
            esp_timer_stop(s_retry_timer);   /* not running is fine */
            esp_timer_start_once(s_retry_timer, (uint64_t) s_backoff_ms * 1000ULL);
            return;
        }

        if (s_retry_num < WIFI_MAX_RETRY) {
            s_retry_num++;
            ESP_LOGW(TAG, "WiFi disconnected (reason=%u: %s), retry %d/%d in %d ms...",
                     (unsigned)reason, wifi_disconnect_reason_str(reason),
                     s_retry_num, WIFI_MAX_RETRY, WIFI_BOOT_RETRY_DELAY_MS);
            esp_timer_stop(s_retry_timer);   /* not running is fine */
            esp_timer_start_once(s_retry_timer, (uint64_t)WIFI_BOOT_RETRY_DELAY_MS * 1000ULL);
        } else {
            ESP_LOGE(TAG, "❌ Giving up after %d attempts (last reason=%u: %s)",
                     WIFI_MAX_RETRY, (unsigned)reason, wifi_disconnect_reason_str(reason));
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "✅ Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num      = 0;
        s_backoff_ms     = 0;
        s_ever_connected = true;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *) event_data;
        s_portal_clients++;
        ESP_LOGI(TAG, "📱 Portal client joined: " MACSTR " (active=%d)",
                 MAC2STR(e->mac), s_portal_clients);

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = (wifi_event_ap_stadisconnected_t *) event_data;
        if (s_portal_clients > 0) s_portal_clients--;
        ESP_LOGI(TAG, "📱 Portal client left: " MACSTR " (active=%d)",
                 MAC2STR(e->mac), s_portal_clients);
    }
}

esp_err_t wifi_manager_init(void)
{
    if (s_initialized) return ESP_OK;

    s_wifi_event_group = xEventGroupCreate();
    s_scan_mutex = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Both netifs exist up front so the portal can be raised at any time
     * without tearing the driver down. */
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif  = esp_netif_create_default_wifi_ap();

    ESP_LOGI(TAG, "⚙️  Using DHCP for automatic IP assignment");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    const esp_timer_create_args_t retry_args = {
        .callback = &retry_timer_cb,
        .name     = "wifi_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &s_retry_timer));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    s_initialized = true;
    return ESP_OK;
}

esp_err_t wifi_connect_sta(const char *ssid, const char *password)
{
    ESP_ERROR_CHECK(wifi_manager_init());

    strlcpy(stored_ssid, ssid, sizeof(stored_ssid));
    s_retry_num = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_config_t wifi_config = {
        .sta = {
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
            .threshold.authmode = WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .capable = true,
                .required = false,
            },
#ifdef CONFIG_ESP_WIFI_ENABLE_WPA3_SAE
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
#endif
        },
    };
    size_t ssid_len = strnlen(ssid, sizeof(wifi_config.sta.ssid));
    memcpy(wifi_config.sta.ssid, ssid, ssid_len);
    size_t pass_len = strnlen(password, sizeof(wifi_config.sta.password));
    memcpy(wifi_config.sta.password, password, pass_len);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* WiFi power save: MIN_MODEM by default (boosted to NONE during OTA),
       or permanently disabled when s_ps_none is enabled via Kconfig / NVS. */
    esp_wifi_set_ps(s_ps_none ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    ESP_LOGI(TAG, "📶 WiFi power save: %s",
             s_ps_none ? "OFF (max throughput)" : "MIN_MODEM (boosted during OTA)");

    ESP_LOGI(TAG, "WiFi initialization complete. Connecting to SSID:%s", ssid);
    return ESP_OK;
}

void wifi_set_ps_none(bool disable_ps)
{
    s_ps_none = disable_ps;
    if (s_initialized && !s_portal_active) {
        esp_wifi_set_ps(s_ps_none ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    }
}

void wifi_power_save_boost(bool on)
{
    if (s_ps_none) return;   /* already off permanently, nothing to toggle */
    esp_err_t err = esp_wifi_set_ps(on ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    ESP_LOGI(TAG, "📶 WiFi power save %s%s", on ? "OFF (boost)" : "back ON",
             err == ESP_OK ? "" : " [failed]");
}

esp_err_t wifi_init_sta(const char *ssid, const char *password)
{
    return wifi_connect_sta(ssid, password);
}

esp_err_t wifi_start_portal(void)
{
    ESP_ERROR_CHECK(wifi_manager_init());

    if (s_portal_active) return ESP_OK;

    if (s_retry_timer) esp_timer_stop(s_retry_timer);
    s_portal_clients = 0;

    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);          /* same MAC the MQTT device id uses */
    snprintf(s_portal_ssid, sizeof(s_portal_ssid), "APC-%02X%02X", mac[4], mac[5]);

    wifi_config_t ap_config = { 0 };
    strlcpy((char *)ap_config.ap.ssid, s_portal_ssid, sizeof(ap_config.ap.ssid));
    ap_config.ap.ssid_len       = strlen(s_portal_ssid);
    ap_config.ap.channel        = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode       = WIFI_AUTH_OPEN;   /* provisioning portal */

    /* Phase 1: scan the neighbourhood in STA-only mode and cache the list BEFORE
     * the SoftAP serves. There is one radio: scanning once the AP is up drags it
     * off the AP channel for seconds, so the AP is slow to appear and drops the
     * client that triggered the scan. Scan first, save the list, then bring the
     * AP up — by which point it is stable and no more scanning happens. */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    do_scan_and_cache();

    /* Phase 2: the AP, now that the list is cached. APSTA rather than AP so the
     * STA netif stays up and a network that comes back on its own is still
     * usable without a power cycle. */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));

    s_portal_active = true;

    esp_netif_ip_info_t ip_info;
    if (s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &ip_info) == ESP_OK) {
        ESP_LOGI(TAG, "🛜  SoftAP \"%s\" up at " IPSTR, s_portal_ssid, IP2STR(&ip_info.ip));
    }

    /* Always the default SoftAP address. Do NOT gate this on esp_netif_get_ip_info():
     * it can report 0.0.0.0 right after start, which silently skipped the DNS task. */
    if (dns_hijack_start(inet_addr(PORTAL_IP_STR)) != ESP_OK) {
        ESP_LOGW(TAG, "DNS hijack failed to start; portal still reachable by IP");
    }

    return ESP_OK;
}

esp_err_t wifi_wait_connected(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE,
            pdFALSE,
            pdMS_TO_TICKS(timeout_ms));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "✅ Connected to WiFi SSID:%s", stored_ssid);
        return ESP_OK;
    }
    if (bits & WIFI_FAIL_BIT) {
        ESP_LOGE(TAG, "❌ WiFi association failed (%d retries)", WIFI_MAX_RETRY);
        return ESP_FAIL;
    }
    ESP_LOGE(TAG, "❌ WiFi connection timeout");
    return ESP_ERR_TIMEOUT;
}

bool wifi_is_connected(void)
{
    if (s_wifi_event_group == NULL) return false;
    EventBits_t bits = xEventGroupGetBits(s_wifi_event_group);
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

bool wifi_portal_active(void)
{
    return s_portal_active;
}

int wifi_portal_client_count(void)
{
    return s_portal_clients;
}

/* ═══════════════ Cached network scan ═══════════════ */

/* Filled once by wifi_start_portal() before the AP serves, or refreshed on
 * demand in STA mode via wifi_scan_now(). */
static char s_scan_json[2048] = "[]";

/* Cap on what we pull out of the driver. A dense 2.4GHz neighbourhood sees well
 * past this and the extra records are the weakest ones, useless in a picker. */
#define SCAN_MAX_RECORDS 32

/* Escape for a JSON string literal. An SSID is whatever a stranger nearby chose
 * to broadcast, so a quote or a backslash in one would otherwise break the whole
 * document and leave the portal with an empty picker. */
static void scan_json_escape(char *dst, const char *src, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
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

static esp_err_t do_scan_and_cache(void)
{
    wifi_scan_config_t scan_cfg = { .show_hidden = false };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);   /* blocking */
    if (err != ESP_OK) {
        /* Leaves the cache intact; the portal falls back to manual entry. */
        ESP_LOGW(TAG, "WiFi scan failed: %s", esp_err_to_name(err));
        return err;
    }

    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > SCAN_MAX_RECORDS) num = SCAN_MAX_RECORDS;
    if (num == 0) {
        ESP_LOGW(TAG, "WiFi scan found nothing");
        if (s_scan_mutex) xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
        strlcpy(s_scan_json, "[]", sizeof(s_scan_json));
        if (s_scan_mutex) xSemaphoreGive(s_scan_mutex);
        return ESP_OK;
    }

    wifi_ap_record_t *aps = calloc(num, sizeof(wifi_ap_record_t));
    if (!aps) {
        /* The driver holds the result list until it is read or cleared; skipping
         * both leaks it until the next scan. */
        esp_wifi_clear_ap_list();
        return ESP_ERR_NO_MEM;
    }
    err = esp_wifi_scan_get_ap_records(&num, aps);
    if (err != ESP_OK) {
        free(aps);
        return err;
    }

    char *tmp = malloc(sizeof(s_scan_json));
    if (!tmp) {
        free(aps);
        return ESP_ERR_NO_MEM;
    }

    /* The driver already returns these strongest-first, which is what puts the
     * best network at the top of the list and therefore preselected. Duplicates
     * are dropped as they are met, so a mesh or an extender broadcasting one name
     * from several BSSIDs appears once, at its strongest. */
    size_t pos = 1, kept = 0;
    tmp[0] = '[';
    for (uint16_t i = 0; i < num; i++) {
        const char *ssid = (const char *)aps[i].ssid;
        if (ssid[0] == '\0') continue;              /* hidden, nothing to show */

        bool dup = false;
        for (uint16_t j = 0; j < i; j++) {
            if (strcmp(ssid, (const char *)aps[j].ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        char esc[132];                              /* 32 chars * 6 for \u00XX */
        scan_json_escape(esc, ssid, sizeof(esc));

        char probe[192];
        int plen = snprintf(probe, sizeof(probe), "{\"s\":\"%s\",\"r\":%d,\"o\":%s}",
                            esc, (int)aps[i].rssi,
                            (aps[i].authmode == WIFI_AUTH_OPEN) ? "true" : "false");
        if (plen < 0 || plen >= (int)sizeof(probe)) continue;

        size_t probe_len = (size_t)plen;
        size_t need = probe_len + 2;                /* comma + closing bracket */
        if (pos + need >= sizeof(s_scan_json)) break;

        if (kept) tmp[pos++] = ',';
        memcpy(tmp + pos, probe, probe_len);
        pos += probe_len;
        kept++;
    }
    tmp[pos++] = ']';
    tmp[pos] = '\0';
    free(aps);

    if (s_scan_mutex) xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    memcpy(s_scan_json, tmp, pos + 1);
    if (s_scan_mutex) xSemaphoreGive(s_scan_mutex);
    free(tmp);

    ESP_LOGI(TAG, "📡 WiFi scan cached: %u networks (%u unique)",
             (unsigned)num, (unsigned)kept);
    return ESP_OK;
}

const char *wifi_scan_json(void)
{
    return s_scan_json;
}

void wifi_scan_json_copy(char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    if (s_scan_mutex) xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    strlcpy(dst, s_scan_json, dst_size);
    if (s_scan_mutex) xSemaphoreGive(s_scan_mutex);
}

esp_err_t wifi_scan_now(void)
{
    if (!s_initialized || s_portal_active) return ESP_ERR_INVALID_STATE;
    return do_scan_and_cache();
}

bool wifi_get_ip_str(char *buf, size_t buf_size)
{
    if (buf == NULL || buf_size == 0) return false;
    buf[0] = '\0';
    if (s_portal_active) {
        strlcpy(buf, PORTAL_IP_STR, buf_size);
        return true;
    }
    if (!wifi_is_connected() || s_sta_netif == NULL) return false;
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(s_sta_netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) {
        return false;
    }
    snprintf(buf, buf_size, IPSTR, IP2STR(&ip_info.ip));
    return true;
}

bool wifi_get_rssi(int *rssi_out)
{
    if (rssi_out == NULL || s_portal_active || !wifi_is_connected()) return false;
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) return false;
    *rssi_out = (int)ap_info.rssi;
    return true;
}

const char *wifi_portal_ssid(void)
{
    return s_portal_ssid;
}
