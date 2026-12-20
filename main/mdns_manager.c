#include "mdns_manager.h"
#include "version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "mdns.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "mdns_manager";

static bool s_mdns_active = false;
static char s_active_hostname[64] = {0};

void mdns_default_friendly_name(char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) return;
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    snprintf(dst, dst_size, "UPS-%02X%02X", mac[4], mac[5]);
}

void mdns_sanitize_hostname(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;

    size_t max_len = dst_size - 1;
    if (max_len > 63) max_len = 63;

    size_t di = 0;
    for (const char *p = src; *p && di < max_len; p++) {
        unsigned char c = (unsigned char)tolower((unsigned char)*p);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
            /* Skip leading hyphens */
            if (di == 0 && c == '-') continue;
            dst[di++] = (char)c;
        }
        /* Spaces and any other unsupported characters are removed */
    }

    /* Trim trailing hyphens */
    while (di > 0 && dst[di - 1] == '-') {
        di--;
    }
    dst[di] = '\0';
}

void mdns_resolve_hostname(char *dst, size_t dst_size,
                           const char *mdns_hostname, const char *device_name)
{
    if (dst == NULL || dst_size == 0) return;

    if (mdns_hostname && mdns_hostname[0] != '\0') {
        mdns_sanitize_hostname(dst, dst_size, mdns_hostname);
        if (dst[0] != '\0') return;
    }

    if (device_name && device_name[0] != '\0') {
        mdns_sanitize_hostname(dst, dst_size, device_name);
        if (dst[0] != '\0') return;
    }

    char fallback[16];
    mdns_default_friendly_name(fallback, sizeof(fallback));
    mdns_sanitize_hostname(dst, dst_size, fallback);
}

static void update_sta_netif_hostname(const char *hostname)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL && hostname && hostname[0] != '\0') {
        esp_err_t err = esp_netif_set_hostname(sta, hostname);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Could not set STA netif hostname to '%s': %s",
                     hostname, esp_err_to_name(err));
        }
    }
}

void mdns_manager_stop(void)
{
    if (s_mdns_active) {
        mdns_free();
        s_mdns_active = false;
        s_active_hostname[0] = '\0';
        ESP_LOGI(TAG, "mDNS stopped");
    }
}

esp_err_t mdns_manager_apply(bool enabled, const char *mdns_hostname, const char *device_name)
{
    char resolved[64];
    mdns_resolve_hostname(resolved, sizeof(resolved), mdns_hostname, device_name);

    /* Always keep STA netif hostname aligned with the resolved name */
    update_sta_netif_hostname(resolved);

    if (!enabled) {
        mdns_manager_stop();
        ESP_LOGI(TAG, "mDNS disabled by configuration");
        return ESP_OK;
    }

    /* Resolve display instance name */
    char instance_name[64];
    if (device_name && device_name[0] != '\0') {
        strlcpy(instance_name, device_name, sizeof(instance_name));
    } else {
        mdns_default_friendly_name(instance_name, sizeof(instance_name));
    }

    if (s_mdns_active) {
        mdns_free();
        s_mdns_active = false;
        s_active_hostname[0] = '\0';
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = mdns_hostname_set(resolved);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_hostname_set('%s') failed: %s", resolved, esp_err_to_name(err));
        mdns_free();
        return err;
    }

    err = mdns_instance_name_set(instance_name);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_instance_name_set('%s') failed: %s", instance_name, esp_err_to_name(err));
    }

    mdns_txt_item_t txt[] = {
        { "product", "APC UPS Bridge" },
        { "version", HMS_ESP_APC_VERSION },
    };
    err = mdns_service_add(instance_name, "_http", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_service_add(_http._tcp) failed: %s", esp_err_to_name(err));
    }

    strlcpy(s_active_hostname, resolved, sizeof(s_active_hostname));
    s_mdns_active = true;
    ESP_LOGI(TAG, "mDNS started: http://%s.local/ (instance: %s)", resolved, instance_name);
    return ESP_OK;
}

const char *mdns_manager_get_hostname(void)
{
    return s_mdns_active ? s_active_hostname : "";
}

bool mdns_manager_is_active(void)
{
    return s_mdns_active;
}
