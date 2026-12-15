#include "mqtt_manager.h"
#include "apc_hid_parser.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mqtt_client.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "mqtt_manager";
static esp_mqtt_client_handle_t mqtt_client = NULL;
static bool mqtt_connected = false;

// Device ID based on MAC address (e.g., "apc_ups_d0cf132fdfdc"),
// or an operator-supplied slug ("apc_ups_<slug>").
static char device_id[48] = {0};
static char mqtt_base_topic[96] = {0};
static uint8_t device_mac[6] = {0};
static char device_display_name[64] = {0};   // HA device.name; blank => "APC UPS (MAC)"
static char id_slug_override[32] = {0};       // blank => MAC-derived id

// Generate unique device ID from slug override, else from MAC address
static void generate_device_id(void)
{
    esp_efuse_mac_get_default(device_mac);

    if (id_slug_override[0] != '\0') {
        snprintf(device_id, sizeof(device_id), "apc_ups_%s", id_slug_override);
    } else {
        snprintf(device_id, sizeof(device_id), "apc_ups_%02x%02x%02x%02x%02x%02x",
                 device_mac[0], device_mac[1], device_mac[2],
                 device_mac[3], device_mac[4], device_mac[5]);
    }

    snprintf(mqtt_base_topic, sizeof(mqtt_base_topic), "homeassistant/sensor/%s", device_id);

    ESP_LOGI(TAG, "📱 Device ID: %s", device_id);
    ESP_LOGI(TAG, "📱 MAC Address: %02X:%02X:%02X:%02X:%02X:%02X",
             device_mac[0], device_mac[1], device_mac[2],
             device_mac[3], device_mac[4], device_mac[5]);
    ESP_LOGI(TAG, "📡 MQTT Base Topic: %s", mqtt_base_topic);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    (void)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "✅ MQTT connected to broker");
        mqtt_connected = true;
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "⚠️ MQTT disconnected");
        mqtt_connected = false;
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "❌ MQTT error");
        break;
    default:
        break;
    }
}

esp_err_t mqtt_init(const char *broker_url, const char *username, const char *password,
                    const char *id_slug, const char *device_name)
{
    // Capture identity overrides (empty => MAC-derived id / default display name)
    if (id_slug && id_slug[0])       strlcpy(id_slug_override, id_slug, sizeof(id_slug_override));
    if (device_name && device_name[0]) strlcpy(device_display_name, device_name, sizeof(device_display_name));

    // Generate unique device ID from slug override or MAC address
    generate_device_id();

    if (broker_url == NULL || broker_url[0] == '\0') {
        ESP_LOGW(TAG, "MQTT broker URL is empty; MQTT disabled until configured via Web UI");
        return ESP_ERR_INVALID_ARG;
    }

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = broker_url,
        .credentials.username = (username && username[0]) ? username : NULL,
        .credentials.authentication.password = (password && password[0]) ? password : NULL,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize MQTT client (check broker URL: %s)", broker_url);
        return ESP_FAIL;
    }

    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(mqtt_client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start MQTT client: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(mqtt_client);
        mqtt_client = NULL;
        return err;
    }

    ESP_LOGI(TAG, "MQTT client started, broker: %s, user: %s",
             broker_url, (username && username[0]) ? username : "(none)");
    return ESP_OK;
}

esp_err_t mqtt_publish_metric(const char *sensor_name, float value, const char *unit)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[128];
    char payload[64];

    snprintf(topic, sizeof(topic), "%s/%s/state", mqtt_base_topic, sensor_name);
    snprintf(payload, sizeof(payload), "%.2f", value);

    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 1, 0);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish to %s", topic);
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t mqtt_publish_string(const char *sensor_name, const char *value)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[128];
    snprintf(topic, sizeof(topic), "%s/%s/state", mqtt_base_topic, sensor_name);

    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, value, 0, 1, 0);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish to %s", topic);
        return ESP_FAIL;
    }

    return ESP_OK;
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
                break;
        }
    }
    dst[di] = '\0';
}

esp_err_t mqtt_publish_discovery(const char *sensor_name, const char *friendly_name, const char *unit, const char *device_class)
{
    if (!mqtt_connected || mqtt_client == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char topic[256];
    char payload[1024];

    // Discovery topic: homeassistant/sensor/<device_id>/<sensor_name>/config
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s/config", device_id, sensor_name);

    // HA device display name: operator override, else "APC UPS (MAC)"
    char dev_name[80];
    if (device_display_name[0] != '\0') {
        strlcpy(dev_name, device_display_name, sizeof(dev_name));
    } else {
        snprintf(dev_name, sizeof(dev_name), "APC UPS (%02X:%02X:%02X:%02X:%02X:%02X)",
                 device_mac[0], device_mac[1], device_mac[2],
                 device_mac[3], device_mac[4], device_mac[5]);
    }

    ups_metrics_t ident;
    apc_hid_get_metrics_snapshot(&ident);

    char fname_esc[128], dev_esc[160], mfg_esc[96], model_esc[96];
    json_escape(fname_esc, friendly_name, sizeof(fname_esc));
    json_escape(dev_esc, dev_name, sizeof(dev_esc));
    json_escape(mfg_esc,
                (ident.ups_manufacturer[0] != '\0') ? ident.ups_manufacturer : "APC",
                sizeof(mfg_esc));
    json_escape(model_esc,
                (ident.ups_model[0] != '\0') ? ident.ups_model : "Back-UPS XS 1000M",
                sizeof(model_esc));

    size_t pos = 0;
    int w = snprintf(payload + pos, sizeof(payload) - pos,
        "{"
        "\"name\":\"%s\","
        "\"state_topic\":\"%s/%s/state\","
        "\"unique_id\":\"%s_%s\","
        "\"device\":{"
            "\"identifiers\":[\"%s\"],"
            "\"name\":\"%s\","
            "\"manufacturer\":\"%s\","
            "\"model\":\"%s\""
        "}",
        fname_esc, mqtt_base_topic, sensor_name, device_id, sensor_name,
        device_id, dev_esc, mfg_esc, model_esc
    );
    if (w < 0 || pos + (size_t)w >= sizeof(payload)) {
        ESP_LOGE(TAG, "Discovery payload overflow for %s", sensor_name);
        return ESP_ERR_NO_MEM;
    }
    pos += (size_t)w;

    if (unit != NULL && unit[0] != '\0') {
        char unit_esc[64];
        json_escape(unit_esc, unit, sizeof(unit_esc));
        w = snprintf(payload + pos, sizeof(payload) - pos, ",\"unit_of_measurement\":\"%s\"", unit_esc);
        if (w < 0 || pos + (size_t)w >= sizeof(payload)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", sensor_name);
            return ESP_ERR_NO_MEM;
        }
        pos += (size_t)w;
    }

    if (device_class != NULL && device_class[0] != '\0') {
        char class_esc[64];
        json_escape(class_esc, device_class, sizeof(class_esc));
        w = snprintf(payload + pos, sizeof(payload) - pos, ",\"device_class\":\"%s\"", class_esc);
        if (w < 0 || pos + (size_t)w >= sizeof(payload)) {
            ESP_LOGE(TAG, "Discovery payload overflow for %s", sensor_name);
            return ESP_ERR_NO_MEM;
        }
        pos += (size_t)w;
    }

    w = snprintf(payload + pos, sizeof(payload) - pos, "}");
    if (w < 0 || pos + (size_t)w >= sizeof(payload)) {
        ESP_LOGE(TAG, "Discovery payload overflow for %s", sensor_name);
        return ESP_ERR_NO_MEM;
    }

    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 1, 1);

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Failed to publish discovery for %s", sensor_name);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Published discovery for %s", sensor_name);
    return ESP_OK;
}

bool mqtt_is_connected(void)
{
    return mqtt_connected;
}
