#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "nvs_flash.h"
#include "mqtt_client.h"

#include "wifi_manager.h"
#include "mqtt_manager.h"
#include "apc_hid_parser.h"
#include "hid_debug.h"
#include "metrics_history.h"
#include "usb_host_manager.h"
#include "http_server.h"
#include "mdns_manager.h"
#include "led_status.h"
#include "version.h"

static const char *TAG = "main";
static app_config_t app_config;

/* Factory reset via hardware button:
 * On ESP32-S3, RST (EN) is hardwired to reset the chip, and holding BOOT
 * (GPIO0) *while* releasing RST enters ROM download mode instead of booting
 * this firmware. So the supported combo is: press & release RST (or power on),
 * then hold BOOT for 5 seconds (also works at any time while running). */
#define FACTORY_RESET_GPIO     GPIO_NUM_0
#define FACTORY_RESET_HOLD_MS  5000
#define FACTORY_RESET_POLL_MS  50

static void boot_button_task(void *arg)
{
    (void)arg;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << FACTORY_RESET_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    uint32_t held_ms = 0;
    bool showing_hold = false;

    while (1) {
        if (gpio_get_level(FACTORY_RESET_GPIO) == 0) {
            held_ms += FACTORY_RESET_POLL_MS;

            if (held_ms >= 200 && !showing_hold) {
                showing_hold = true;
                ESP_LOGW(TAG, "🔘 BOOT held — keep holding %ds for factory reset...",
                         FACTORY_RESET_HOLD_MS / 1000);
                led_status_set(LED_STATE_FACTORY_RESET_HOLD);
            }

            if (held_ms >= FACTORY_RESET_HOLD_MS) {
                ESP_LOGW(TAG, "⚠️ Factory reset triggered via BOOT button!");
                led_status_set(LED_STATE_FACTORY_RESET);

                nvs_handle_t nvs;
                esp_err_t err = nvs_open("config", NVS_READWRITE, &nvs);
                if (err == ESP_OK) {
                    err = nvs_erase_all(nvs);
                    if (err == ESP_OK) err = nvs_commit(nvs);
                    nvs_close(nvs);
                }
                if (err == ESP_OK) {
                    ESP_LOGW(TAG, "✅ NVS config erased — rebooting into setup portal");
                } else {
                    ESP_LOGE(TAG, "❌ Factory reset NVS erase failed: %s", esp_err_to_name(err));
                }

                vTaskDelay(pdMS_TO_TICKS(1200));
                esp_restart();
            }
        } else {
            if (showing_hold) {
                ESP_LOGI(TAG, "🔘 BOOT released early — factory reset cancelled");
                led_status_set(wifi_is_connected() ? LED_STATE_WIFI_UP : LED_STATE_WIFI_DOWN);
                showing_hold = false;
            }
            held_ms = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(FACTORY_RESET_POLL_MS));
    }
}

static void metrics_sample_timer_cb(void *arg)
{
    (void)arg;
    ups_metrics_t m;
    if (apc_hid_get_metrics_snapshot(&m) && m.valid) {
        metrics_history_sample_if_due(&m, (uint64_t)(esp_timer_get_time() / 1000));
    }
}

static void publish_ha_discovery(void)
{
    // Publish Home Assistant discovery configs
    ESP_LOGI(TAG, "📡 Publishing MQTT discovery configs...");
    ESP_LOGI(TAG, "💡 Each UPS bridge has unique device ID based on MAC address");

    // Battery metrics
    mqtt_publish_discovery("battery_charge", "Battery Charge", "%", "battery");
    mqtt_publish_discovery("battery_voltage", "Battery Voltage", "V", "voltage");
    mqtt_publish_discovery("battery_voltage_nominal", "Battery Nominal Voltage", "V", "voltage");
    mqtt_publish_discovery("battery_runtime", "Battery Runtime", "s", "duration");
    mqtt_publish_discovery("battery_runtime_low", "Battery Low Runtime", "s", "duration");
    mqtt_publish_discovery("battery_charge_low", "Battery Low Charge", "%", "battery");
    mqtt_publish_discovery("battery_charge_warning", "Battery Warning Charge", "%", "battery");
    mqtt_publish_discovery("battery_type", "Battery Type", NULL, NULL);
    mqtt_publish_discovery("battery_mfr_date", "Battery Manufacture Date", NULL, NULL);

    // Input power metrics
    mqtt_publish_discovery("input_voltage", "Input Voltage", "V", "voltage");
    mqtt_publish_discovery("input_voltage_nominal", "Input Nominal Voltage", "V", "voltage");
    // NOTE: input_frequency not available - UPS reports 0 Hz (hardware limitation)
    // mqtt_publish_discovery("input_frequency", "Input Frequency", "Hz", "frequency");
    mqtt_publish_discovery("input_transfer_low", "Low Voltage Transfer", "V", "voltage");
    mqtt_publish_discovery("input_transfer_high", "High Voltage Transfer", "V", "voltage");
    mqtt_publish_discovery("input_sensitivity", "Input Sensitivity", NULL, NULL);
    mqtt_publish_discovery("input_transfer_reason", "Last Transfer Reason", NULL, NULL);

    // Output/Load metrics
    // NOTE: output_voltage not available - line-interactive UPS doesn't measure output (hardware limitation)
    // mqtt_publish_discovery("output_voltage", "Output Voltage", "V", "voltage");
    mqtt_publish_discovery("load_percent", "Load", "%", "power_factor");
    mqtt_publish_discovery("nominal_power", "Nominal Power", "W", "power");

    // UPS status and timers
    mqtt_publish_discovery("status", "UPS Status", NULL, NULL);
    mqtt_publish_discovery("beeper_status", "Beeper Status", NULL, NULL);
    // Note: delay_shutdown removed - not available in HID reports
    // mqtt_publish_discovery("delay_shutdown", "Shutdown Delay", "s", "duration");
    mqtt_publish_discovery("delay_reboot", "Reboot Delay", "s", "duration");
    mqtt_publish_discovery("shutdown_timer", "Shutdown Timer", "s", "duration");
    mqtt_publish_discovery("self_test_result", "Self-Test Result", NULL, NULL);

    // Device information
    // Now available: fetched from USB string descriptor 7 (APC_UPS_FirmwareRevision)
    mqtt_publish_discovery("firmware_version", "Firmware Version", NULL, NULL);
    mqtt_publish_discovery("ups_serial", "Serial Number", NULL, NULL);
    mqtt_publish_discovery("driver_name", "Driver Name", NULL, NULL);
    mqtt_publish_discovery("driver_version", "Driver Version", NULL, NULL);
    mqtt_publish_discovery("driver_state", "Driver State", NULL, NULL);
    mqtt_publish_discovery("power_failure", "Power Failure", NULL, NULL);
}

// Task to publish UPS metrics periodically
static void mqtt_publish_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "📊 MQTT publish task started");

    bool discovery_sent = false;
    bool discovery_has_usb_ident = false;
    bool was_connected = false;

    while (1) {
        if (!mqtt_is_connected()) {
            if (!discovery_sent) {
                ESP_LOGI(TAG, "Waiting for MQTT connection...");
            } else {
                ESP_LOGW(TAG, "⚠️ MQTT not connected, skipping publish");
            }
            was_connected = false;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        ups_metrics_t metrics;
        apc_hid_get_metrics_snapshot(&metrics);

        bool has_usb_ident = (metrics.ups_manufacturer[0] != '\0' ||
                              metrics.ups_model[0] != '\0');
        if (!discovery_sent || !was_connected || (has_usb_ident && !discovery_has_usb_ident)) {
            publish_ha_discovery();
            discovery_sent = true;
            discovery_has_usb_ident = has_usb_ident;
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        was_connected = true;

        if (metrics.valid) {
            ESP_LOGI(TAG, "═══════════════════════════════════════════");
            ESP_LOGI(TAG, "📤 PUBLISHING TO MQTT");
            ESP_LOGI(TAG, "   Broker: %s", app_config.mqtt_url);
            ESP_LOGI(TAG, "   Base Topic: homeassistant/sensor/apc_ups");
            ESP_LOGI(TAG, "");

            // Publish key metrics with detailed logging
            ESP_LOGI(TAG, "   📊 battery_charge → %.1f%%", metrics.battery_charge);
            mqtt_publish_metric("battery_charge", metrics.battery_charge, "%");

            ESP_LOGI(TAG, "   ⏱️  battery_runtime → %.0f seconds (%.1f min)",
                     metrics.battery_runtime, metrics.battery_runtime / 60.0f);
            mqtt_publish_metric("battery_runtime", metrics.battery_runtime, "s");

            ESP_LOGI(TAG, "   🔋 battery_voltage → %.1fV", metrics.battery_voltage);
            mqtt_publish_metric("battery_voltage", metrics.battery_voltage, "V");

            // Battery additional metrics
            if (metrics.battery_nominal_voltage > 0) {
                mqtt_publish_metric("battery_voltage_nominal", metrics.battery_nominal_voltage, "V");
            }
            if (metrics.low_battery_runtime_threshold > 0) {
                mqtt_publish_metric("battery_runtime_low", metrics.low_battery_runtime_threshold, "s");
            }
            if (metrics.low_battery_charge_threshold > 0) {
                mqtt_publish_metric("battery_charge_low", metrics.low_battery_charge_threshold, "%");
            }
            if (metrics.battery_warning_threshold > 0) {
                mqtt_publish_metric("battery_charge_warning", metrics.battery_warning_threshold, "%");
            }
            if (strlen(metrics.battery_type) > 0) {
                mqtt_publish_string("battery_type", metrics.battery_type);
            }
            if (strlen(metrics.battery_mfr_date) > 0) {
                mqtt_publish_string("battery_mfr_date", metrics.battery_mfr_date);
            }

            ESP_LOGI(TAG, "   ⚡ input_voltage → %.1fV", metrics.input_voltage);
            mqtt_publish_metric("input_voltage", metrics.input_voltage, "V");

            // Input power additional metrics
            if (metrics.input_voltage_nominal > 0) {
                mqtt_publish_metric("input_voltage_nominal", metrics.input_voltage_nominal, "V");
            }
            if (metrics.low_voltage_transfer > 0) {
                mqtt_publish_metric("input_transfer_low", metrics.low_voltage_transfer, "V");
            }
            if (metrics.high_voltage_transfer > 0) {
                mqtt_publish_metric("input_transfer_high", metrics.high_voltage_transfer, "V");
            }
            if (strlen(metrics.input_sensitivity) > 0) {
                mqtt_publish_string("input_sensitivity", metrics.input_sensitivity);
            }
            if (strlen(metrics.last_transfer_reason) > 0) {
                mqtt_publish_string("input_transfer_reason", metrics.last_transfer_reason);
            }

            ESP_LOGI(TAG, "   📈 load_percent → %.1f%%", metrics.load_percent);
            mqtt_publish_metric("load_percent", metrics.load_percent, "%");

            if (metrics.nominal_power > 0) {
                ESP_LOGI(TAG, "   ⚡ nominal_power → %.0fW", metrics.nominal_power);
                mqtt_publish_metric("nominal_power", metrics.nominal_power, "W");
            }

            ESP_LOGI(TAG, "   🚦 status → %s", metrics.status_string);
            mqtt_publish_string("status", metrics.status_string);

            // UPS configuration and timers
            if (strlen(metrics.beeper_status) > 0) {
                mqtt_publish_string("beeper_status", metrics.beeper_status);
            }

            // Publish delay_before_reboot (Report 0x13) - configuration value
            if (metrics.delay_before_reboot > 0) {
                mqtt_publish_metric("delay_reboot", metrics.delay_before_reboot, "s");
            }

            // Shutdown timer (Report 0x15 = Power page 0x57 DelayBeforeShutdown).
            // Can be negative (-1 = not active).
            mqtt_publish_metric("shutdown_timer", metrics.shutdown_timer, "s");

            // Self-test result
            if (strlen(metrics.self_test_result) > 0) {
                mqtt_publish_string("self_test_result", metrics.self_test_result);
            }

            // Device information
            if (strlen(metrics.firmware_version) > 0) {
                mqtt_publish_string("firmware_version", metrics.firmware_version);
            }
            if (strlen(metrics.ups_serial) > 0) {
                mqtt_publish_string("ups_serial", metrics.ups_serial);
            }
            if (strlen(metrics.driver_name) > 0) {
                mqtt_publish_string("driver_name", metrics.driver_name);
            }
            if (strlen(metrics.driver_version) > 0) {
                mqtt_publish_string("driver_version", metrics.driver_version);
            }
            if (strlen(metrics.driver_state) > 0) {
                mqtt_publish_string("driver_state", metrics.driver_state);
            }
            if (strlen(metrics.power_failure_status) > 0) {
                mqtt_publish_string("power_failure", metrics.power_failure_status);
            }

            ESP_LOGI(TAG, "");
            ESP_LOGI(TAG, "✅ MQTT PUBLISH COMPLETE");
            ESP_LOGI(TAG, "🔋 Summary: %s | Battery: %.0f%% | Load: %.0f%%",
                     metrics.status_string,
                     metrics.battery_charge,
                     metrics.load_percent);
            ESP_LOGI(TAG, "═══════════════════════════════════════════");
        } else {
            ESP_LOGW(TAG, "⚠️ No valid UPS metrics available");
        }

        vTaskDelay(pdMS_TO_TICKS(app_config.publish_interval_ms));
    }
}

// Simulated UPS data task (for testing without USB device)
static void simulate_ups_data_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "🧪 Simulated UPS data task started (for testing)");

    ups_metrics_t test_metrics;
    apc_hid_get_metrics_snapshot(&test_metrics);
    strlcpy(test_metrics.driver_state, "simulated", sizeof(test_metrics.driver_state));
    test_metrics.battery_charge = 100.0f;
    test_metrics.battery_voltage = 13.7f;
    test_metrics.battery_runtime = 2420.0f;
    test_metrics.input_voltage = 121.0f;
    test_metrics.load_percent = 14.0f;
    test_metrics.status = (ups_status_t){
        .online = true,
        .discharging = false,
        .charging = false,
        .low_battery = false,
    };
    test_metrics.valid = true;

    while (1) {
        // Simulate slight variations
        test_metrics.battery_charge = 95.0f + (esp_random() % 6);
        test_metrics.load_percent = 10.0f + (esp_random() % 10);
        test_metrics.input_voltage = 118.0f + ((esp_random() % 5) * 0.5f);

        // Publish simulated metrics directly (do not feed struct bytes to HID report parser)
        apc_hid_set_metrics(&test_metrics);

        vTaskDelay(pdMS_TO_TICKS(CONFIG_UPS_POLL_INTERVAL_MS));
    }
}

// Build timestamp - updated on every compile
#define BUILD_TIMESTAMP __DATE__ " " __TIME__
#define FIRMWARE_VERSION HMS_ESP_APC_VERSION

/* The ones that actually distinguish a healthy restart from a crash. PANIC,
   INT_WDT and TASK_WDT mean the firmware died; BROWNOUT means the supply did. */
static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:  return "power on";
        case ESP_RST_SW:       return "software restart (esp_restart)";
        case ESP_RST_PANIC:    return "PANIC / exception";
        case ESP_RST_INT_WDT:  return "INTERRUPT WATCHDOG";
        case ESP_RST_TASK_WDT: return "TASK WATCHDOG";
        case ESP_RST_WDT:      return "other watchdog";
        case ESP_RST_BROWNOUT: return "BROWNOUT (supply sagged)";
        case ESP_RST_DEEPSLEEP:return "deep sleep wake";
        case ESP_RST_EXT:      return "external reset pin";
        default:               return "unknown";
    }
}

static bool ota_is_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    return (running != NULL &&
            esp_ota_get_state_partition(running, &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY);
}

void app_main(void)
{
    ESP_LOGI(TAG, "═══════════════════════════════════════════");
    ESP_LOGI(TAG, "🚀 APC USB-MQTT Bridge Starting");
    ESP_LOGI(TAG, "   Version: %s", FIRMWARE_VERSION);
    ESP_LOGI(TAG, "   Build: %s", BUILD_TIMESTAMP);
    /* Why the last boot happened. A board that restarts on its own tells you
       nothing over the network — the ROM prints its rst: reason to UART only,
       and the 80-line log ring has overwritten it long before anyone can fetch
       /status. Chasing the v1.16.0 OTA failures came down to guessing between a
       watchdog, a panic and a brownout with no way to tell them apart. */
    ESP_LOGI(TAG, "   Last reset: %s", reset_reason_str(esp_reset_reason()));
    ESP_LOGI(TAG, "═══════════════════════════════════════════");

    // BOOT DELAY: Give 10 seconds to flash new firmware before USB host takes over
    ESP_LOGW(TAG, "⏳ Boot delay: 10 seconds for firmware update window...");
    for (int i = 10; i > 0; i--) {
        ESP_LOGI(TAG, "⏱️  %d seconds remaining (press RESET to abort and stay in programming mode)", i);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGI(TAG, "✅ Boot delay complete, continuing...");

    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Load config from NVS (with Kconfig defaults as fallback)
    config_load(&app_config);
    ESP_LOGI(TAG, "📋 Config: WiFi=%s, MQTT=%s, Interval=%lums",
             app_config.wifi_ssid, app_config.mqtt_url,
             (unsigned long)app_config.publish_interval_ms);

    const bool pending_verify = ota_is_pending_verify();
    if (pending_verify) {
        const esp_partition_t *running = esp_ota_get_running_partition();
        ESP_LOGW(TAG, "🔄 OTA boot pending verification on partition '%s'",
                 running ? running->label : "?");
    }

    // Initialize HID parser, debug ring lock, and 60-min metrics history
    apc_hid_parser_init();
    hid_debug_init();
    metrics_history_init();
    {
        esp_timer_handle_t hist_timer = NULL;
        const esp_timer_create_args_t hist_args = {
            .callback = &metrics_sample_timer_cb,
            .name     = "metrics_hist",
        };
        if (esp_timer_create(&hist_args, &hist_timer) == ESP_OK) {
            esp_timer_start_periodic(hist_timer, 15000000ULL); /* check every 15s; records every 60s */
        }
    }

    /* Starts in the slow red pulse; goes 3x green flash + solid green once WiFi is up. */
    led_status_init(app_config.led_enabled, app_config.led_gpio,
                    app_config.led_ws2812, app_config.led_active_low);
    led_status_set(LED_STATE_WIFI_DOWN);

    /* Monitor BOOT (GPIO0) for factory reset (hold 5s after RST or while running). */
    xTaskCreate(boot_button_task, "boot_btn", 2560, NULL, 3, NULL);

    /* Two ways into the config portal: nothing was ever saved to NVS, or the
     * saved network refuses us for WIFI_MAX_RETRY attempts. */
    bool start_portal = false;

    if (!app_config.provisioned) {
        ESP_LOGW(TAG, "🛜  No saved config in NVS — starting SoftAP portal");
        start_portal = true;
    } else {
        ESP_LOGI(TAG, "📶 Initializing WiFi...");
        wifi_set_ps_none(app_config.wifi_ps_none);
        ESP_ERROR_CHECK(wifi_connect_sta(app_config.wifi_ssid, app_config.wifi_pass));

        if (wifi_wait_connected(60000) != ESP_OK) {
            if (pending_verify) {
                ESP_LOGE(TAG, "❌ OTA verification failed: could not join saved WiFi — rolling back");
                esp_ota_mark_app_invalid_rollback_and_reboot();
                ESP_LOGW(TAG, "⚠️ Rollback unavailable (no valid previous slot), falling back to portal");
            }
            ESP_LOGW(TAG, "🛜  Could not join \"%s\" — starting SoftAP portal",
                     app_config.wifi_ssid);
            start_portal = true;
        }
    }

    if (start_portal) {
        ESP_ERROR_CHECK(wifi_start_portal());
        esp_err_t http_err = http_server_start(&app_config);
        ESP_LOGW(TAG, "════════════ CONFIG PORTAL ════════════");
        ESP_LOGW(TAG, "  Join open WiFi \"%s\"", wifi_portal_ssid());
        ESP_LOGW(TAG, "  Then browse to http://192.168.4.1/");
        ESP_LOGW(TAG, "  (any address redirects there)");
        ESP_LOGW(TAG, "═══════════════════════════════════════");
        if (pending_verify && http_err == ESP_OK && !app_config.provisioned) {
            esp_err_t ok_err = esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "✅ OTA image confirmed in unprovisioned portal mode (%s)",
                     esp_err_to_name(ok_err));
        }
        if (app_config.provisioned) {
            /* Fallback portal after a power outage: if nobody connects for 5 minutes,
               reboot to retry the saved WiFi network (e.g. router took longer to boot). */
            const int portal_timeout_s = 300;
            int idle_s = 0;
            ESP_LOGI(TAG, "⏱️  Provisioned fallback portal: rebooting to retry \"%s\" after %ds idle",
                     app_config.wifi_ssid, portal_timeout_s);
            while (idle_s < portal_timeout_s) {
                vTaskDelay(pdMS_TO_TICKS(5000));
                if (wifi_portal_client_count() > 0) {
                    idle_s = 0;
                } else {
                    idle_s += 5;
                }
            }
            ESP_LOGW(TAG, "🔄 No portal client for %ds — rebooting to retry \"%s\"",
                     portal_timeout_s, app_config.wifi_ssid);
            esp_restart();
        }
        return;   /* unprovisioned portal stays up indefinitely; saving reboots the device */
    }

    led_status_set(LED_STATE_WIFI_UP);   /* 3x green flash, then solid green */

    // Start mDNS (.local) if enabled (also sets STA netif hostname)
    mdns_manager_apply(app_config.mdns_enabled, app_config.mdns_hostname, app_config.device_name);

    // Start HTTP server (config UI + status/logs)
    ESP_LOGI(TAG, "🌐 Starting HTTP server...");
    esp_err_t http_err = http_server_start(&app_config);
    if (pending_verify && http_err != ESP_OK) {
        ESP_LOGE(TAG, "❌ OTA verification failed: HTTP server failed (%s) — rolling back",
                 esp_err_to_name(http_err));
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }

    // Initialize MQTT
    ESP_LOGI(TAG, "📡 Initializing MQTT...");
    esp_err_t mqtt_err = mqtt_init(app_config.mqtt_url, app_config.mqtt_user, app_config.mqtt_pass,
                                   app_config.device_slug, app_config.device_name);
    if (mqtt_err != ESP_OK) {
        ESP_LOGW(TAG, "⚠️ MQTT disabled (%s) — configure Broker URL in Web UI and reboot",
                 esp_err_to_name(mqtt_err));
    } else {
        ESP_LOGI(TAG, "DEBUG: MQTT init complete");
    }

    // Initialize USB Host
    ESP_LOGI(TAG, "DEBUG: About to init USB Host");
    ESP_LOGI(TAG, "🔌 Initializing USB Host on GPIO19/20...");
    esp_err_t usb_err = usb_host_init();
    ESP_LOGI(TAG, "DEBUG: usb_host_init returned: 0x%x (%s)", usb_err, esp_err_to_name(usb_err));

    if (usb_err == ESP_OK) {
        ESP_LOGI(TAG, "✅ USB Host initialized, creating USB task");
        xTaskCreate(usb_host_task, "usb_host", 4096, NULL, 5, NULL);
    } else {
        ESP_LOGW(TAG, "⚠️ USB Host init failed: %s, falling back to simulated data", esp_err_to_name(usb_err));
        xTaskCreate(simulate_ups_data_task, "simulate_ups", 4096, NULL, 3, NULL);
    }

    if (mqtt_err == ESP_OK) {
        ESP_LOGI(TAG, "DEBUG: USB setup complete, creating MQTT publish task");
        // Create MQTT publish task
        xTaskCreate(mqtt_publish_task, "mqtt_publish", 4096, NULL, 4, NULL);
    }

    ESP_LOGI(TAG, "=== ✅ APC USB-MQTT Bridge Running ===");
    ESP_LOGI(TAG, "WiFi: Connected to %s", app_config.wifi_ssid);
    ESP_LOGI(TAG, "MQTT Broker: %s",
             app_config.mqtt_url[0] ? app_config.mqtt_url : "(disabled - configure via Web UI)");
    ESP_LOGI(TAG, "🌐 Web UI: http://<device-ip>/  Status: http://<device-ip>/status");
    if (mdns_manager_is_active()) {
        ESP_LOGI(TAG, "🌐 mDNS:   http://%s.local/", mdns_manager_get_hostname());
    }
#ifdef DISABLE_USB_HOST
    ESP_LOGW(TAG, "🐛 DEBUG MODE: USB Host disabled, using simulated data only");
#endif

    if (pending_verify) {
        ESP_LOGI(TAG, "⏳ Verifying new OTA image for 15s before confirming...");
        vTaskDelay(pdMS_TO_TICKS(15000));
        if (http_err == ESP_OK && wifi_is_connected()) {
            esp_err_t ok_err = esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "✅ OTA image verified and confirmed (%s)", esp_err_to_name(ok_err));
        } else {
            ESP_LOGE(TAG, "❌ OTA verification failed after startup — rolling back");
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
    }
}
