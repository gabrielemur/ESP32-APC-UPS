/*
 * ═══════════════════════════════════════════════════════════════════════════
 * APC UPS USB HOST MANAGER - Comprehensive Architecture Overview
 * ═══════════════════════════════════════════════════════════════════════════
 *
 * PURPOSE:
 * This module handles USB communication with an APC Back-UPS via USB HID protocol.
 * The ESP32-S3 acts as a USB HOST (like your computer), and the UPS acts as a
 * USB DEVICE (like a keyboard or mouse).
 *
 * WHY TWO TYPES OF USB TRANSFERS?
 * ─────────────────────────────────────────────────────────────────────────
 * 1. INTERRUPT TRANSFERS (Automatic, pushed by UPS):
 *    - The UPS automatically sends status updates every ~200-2000ms
 *    - These contain: battery charge, runtime, status bits (online/charging)
 *    - Think of this like the UPS "tapping you on the shoulder" with updates
 *    - Example reports: 0x06 (status), 0x0C (charge+runtime), 0x16 (detailed status)
 *
 * 2. CONTROL TRANSFERS / GET_REPORT (On-demand, we ask the UPS):
 *    - We must actively REQUEST certain data by asking for specific "Feature Reports"
 *    - These contain: voltage, load percentage, transfer thresholds
 *    - Think of this like us "asking a question" and waiting for the answer
 *    - Example reports: 0x09 (battery voltage), 0x31 (input voltage), 0x50 (load %)
 *
 * WHY DOESN'T THE UPS SEND EVERYTHING VIA INTERRUPTS?
 * ─────────────────────────────────────────────────────────────────────────
 * - USB HID devices categorize data into "Input Reports" (pushed) and
 *   "Feature Reports" (polled on request)
 * - Status data that changes frequently → Input Reports (interrupt transfers)
 * - Configuration/slow-changing data → Feature Reports (control transfers)
 * - This is standard HID behavior, not specific to APC
 *
 * THE CALLBACK MYSTERY - WHY WAS IT SO HARD?
 * ─────────────────────────────────────────────────────────────────────────
 * In ESP-IDF, USB transfers complete asynchronously via CALLBACKS:
 * - When you submit a transfer, it returns immediately (non-blocking)
 * - Later, when data arrives, a callback function fires
 * - BUT: Callbacks only fire when you call usb_host_xxx_handle_events()
 *
 * TWO LEVELS OF EVENT HANDLING (This was the key breakthrough!):
 * 1. usb_host_lib_handle_events()    - Library level (device connections, control transfers)
 * 2. usb_host_client_handle_events() - Client level (transfer completion callbacks)
 *
 * FOR INTERRUPT TRANSFERS: Only client events needed
 * FOR CONTROL TRANSFERS: BOTH lib AND client events needed
 *
 * This is why GET_REPORT was timing out - we weren't processing library events!
 *
 * THREAD SAFETY:
 * ─────────────────────────────────────────────────────────────────────────
 * - transfer_mutex: Prevents interrupt and control transfers from running simultaneously
 * - transfer_done: Semaphore to signal when a transfer callback has fired
 *
 * DATA FLOW:
 * ─────────────────────────────────────────────────────────────────────────
 * USB Device → Interrupt Transfer → Raw HID Report (bytes) →
 * apc_hid_parser.c (decode) → ups_metrics_t struct →
 * main.c (MQTT publish) → Home Assistant
 *
 * ═══════════════════════════════════════════════════════════════════════════
 */

#include "usb_host_manager.h"
#include "apc_hid_parser.h"
#include "hid_pdc.h"
#include "ups_map.h"
#include "hid_debug.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "usb/usb_host.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "usb_host";

//══════════════════════════════════════════════════════════════════════════════
// USB DEVICE IDENTIFICATION
//══════════════════════════════════════════════════════════════════════════════
// A PID table cannot answer "is this a UPS". Whether a device speaks the HID
// Power Device Class is stated in its own report descriptor (Usage Page 0x84),
// so that is what we test, in the task loop once the descriptor has been read.
// Any device exposing a HID interface gets that far.
//
// The APC IDs stay only as a fast path and as documentation of what shipped:
// VID 0x051D = American Power Conversion
// PID 0x0002 = Back-UPS series (Back-UPS XS 1000M, etc.)
// PID 0x0003 = Smart-UPS series (Smart-UPS C 1500, etc.)
#define APC_VID 0x051d
#define APC_PID_BACKUPS  0x0002
#define APC_PID_SMARTUPS 0x0003
#define IS_APC_UPS(vid, pid) ((vid) == APC_VID && ((pid) == APC_PID_BACKUPS || (pid) == APC_PID_SMARTUPS))

// USB class code for HID. Interface class, not device class: UPSes report
// class 0 at device level and 3 on the interface.
#define USB_CLASS_HID 0x03

#ifndef CONFIG_UPS_POLL_INTERVAL_MS
#define CONFIG_UPS_POLL_INTERVAL_MS 5000
#endif

//══════════════════════════════════════════════════════════════════════════════
// USB HOST STATE TRACKING
//══════════════════════════════════════════════════════════════════════════════
// These variables track the current state of the USB connection
static bool ups_connected = false;           // Is UPS physically connected?
static bool interface_claimed = false;       // Has HID_INTERFACE been claimed?
static usb_host_client_handle_t usb_client = NULL;  // Our USB client handle
static usb_device_handle_t ups_device = NULL;       // Handle to the UPS device
static usb_device_handle_t pending_close_device = NULL; // Device to release/close outside callback

// Set when a UPS is claimed; the USB task then fetches the HID report descriptor.
// The fetch cannot run inside the client event callback: waiting on a control
// transfer pumps usb_host_client_handle_events(), which we are already inside.
static bool need_report_descriptor = false;
static bool need_initial_poll = false;

//══════════════════════════════════════════════════════════════════════════════
// GENERIC HID POWER DEVICE CLASS DECODE (shadow of apc_hid_parser)
//══════════════════════════════════════════════════════════════════════════════
// Parsed from the device's own report descriptor. While shadow mode is on this
// runs alongside the hand-written parser and only feeds /hid; MQTT still
// publishes apc_hid_parser's numbers until the two are shown to agree.
static hid_pdc_map_t  pdc_map;
static ups_metrics_t  generic_metrics;
static bool           pdc_map_valid = false;

// Feature report IDs derived from the descriptor, replacing the hardcoded
// poll_reports[] list. Falls back to that list if the derivation comes up empty.
static uint8_t derived_poll[32];
static int     derived_poll_n = 0;

// Identity of whatever is plugged in, kept even when it turns out not to be a
// UPS, so /hid can identify unknown hardware without a NUT box.
static uint16_t attached_vid = 0;
static uint16_t attached_pid = 0;
static bool     attached_is_power_device = false;

//══════════════════════════════════════════════════════════════════════════════
// HID (Human Interface Device) CONFIGURATION
//══════════════════════════════════════════════════════════════════════════════
// HID Interface: UPS uses interface 0 for all HID communication
#define HID_INTERFACE 0

// HID Interrupt Endpoint: 0x81 means IN endpoint 1 (device-to-host)
// This is where the UPS automatically sends status updates
#define HID_INTERRUPT_IN_EP 0x81

/*
 * Does this device expose a HID interface?
 *
 * This is the admission test that replaced the VID/PID gate, and it is
 * deliberately permissive: it lets any HID device through so that its report
 * descriptor can be read. The real question, "does it declare Usage Page 0x84",
 * is answered in the task loop, where a control transfer is legal. Asking it
 * here would deadlock, because waiting on a transfer pumps the very event loop
 * this callback is running inside.
 */
static bool device_has_hid_interface(usb_device_handle_t dev_hdl)
{
    const usb_config_desc_t *config_desc;
    if (usb_host_get_active_config_descriptor(dev_hdl, &config_desc) != ESP_OK) {
        return false;
    }

    int offset = 0;
    const usb_intf_desc_t *intf =
        usb_parse_interface_descriptor(config_desc, HID_INTERFACE, 0, &offset);

    return (intf != NULL && intf->bInterfaceClass == USB_CLASS_HID);
}

// USB Host client event handler
static void usb_host_client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    ESP_LOGI(TAG, "DEBUG: Event callback triggered, event=%d", event_msg->event);

    switch (event_msg->event) {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
            ESP_LOGI(TAG, "🆕 New USB device detected (addr=%d)", event_msg->new_dev.address);

            // Open the device
            usb_device_handle_t dev_hdl;
            esp_err_t err = usb_host_device_open(usb_client, event_msg->new_dev.address, &dev_hdl);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to open device: %s", esp_err_to_name(err));
                break;
            }

            // Get device descriptor
            const usb_device_desc_t *dev_desc;
            err = usb_host_get_device_descriptor(dev_hdl, &dev_desc);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to get device descriptor: %s", esp_err_to_name(err));
                usb_host_device_close(usb_client, dev_hdl);
                break;
            }

            ESP_LOGI(TAG, "DEBUG: Device VID:PID = %04X:%04X", dev_desc->idVendor, dev_desc->idProduct);

            if (ups_device != NULL) {
                ESP_LOGW(TAG, "⚠️ UPS device already attached, ignoring %04X:%04X (addr=%d)",
                         dev_desc->idVendor, dev_desc->idProduct, event_msg->new_dev.address);
                usb_host_device_close(usb_client, dev_hdl);
                break;
            }

            // Remember what is attached even if it turns out not to be a UPS,
            // so /hid can identify unknown hardware.
            attached_vid = dev_desc->idVendor;
            attached_pid = dev_desc->idProduct;
            attached_is_power_device = false;

            // Admit any HID device. Whether it is a UPS is decided from its
            // report descriptor in the task loop, not from this ID pair.
            if (IS_APC_UPS(dev_desc->idVendor, dev_desc->idProduct) ||
                device_has_hid_interface(dev_hdl)) {
                ESP_LOGI(TAG, "🔌 HID device found, VID:PID = %04X:%04X (checking for Power Device page)",
                         dev_desc->idVendor, dev_desc->idProduct);

                // Claim HID interface FIRST before marking device connected
                err = usb_host_interface_claim(usb_client, dev_hdl, HID_INTERFACE, 0);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to claim interface: %s", esp_err_to_name(err));
                    usb_host_device_close(usb_client, dev_hdl);
                    break;
                }

                ESP_LOGI(TAG, "✅ HID interface claimed successfully");
                ups_device = dev_hdl;
                interface_claimed = true;
                ups_connected = true;
                need_report_descriptor = true;

                // Get configuration descriptor to inspect endpoints (after claiming)
                const usb_config_desc_t *config_desc;
                err = usb_host_get_active_config_descriptor(dev_hdl, &config_desc);
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "📋 Config: %d interfaces", config_desc->bNumInterfaces);

                    // Parse interfaces and endpoints (don't claim again!)
                    int offset = 0;
                    const usb_intf_desc_t *intf = usb_parse_interface_descriptor(config_desc, HID_INTERFACE, 0, &offset);
                    if (intf) {
                        ESP_LOGI(TAG, "  Interface %d: class=0x%02X, endpoints=%d",
                                 HID_INTERFACE, intf->bInterfaceClass, intf->bNumEndpoints);

                        // Log endpoints
                        int ep_offset = offset;
                        for (int e = 0; e < intf->bNumEndpoints; e++) {
                            const usb_ep_desc_t *ep = usb_parse_endpoint_descriptor_by_index(intf, e, config_desc->wTotalLength, &ep_offset);
                            if (ep) {
                                ESP_LOGI(TAG, "    Endpoint 0x%02X: type=%d, maxPacket=%d",
                                         ep->bEndpointAddress,
                                         ep->bmAttributes & 0x03,
                                         ep->wMaxPacketSize);
                            }
                        }
                    }
                }
            } else {
                ESP_LOGI(TAG, "⚠️ Not a HID device (VID:PID = %04X:%04X), ignoring",
                         dev_desc->idVendor, dev_desc->idProduct);
                usb_host_device_close(usb_client, dev_hdl);
            }
            break;

        case USB_HOST_CLIENT_EVENT_DEV_GONE:
            ESP_LOGW(TAG, "🚫 USB device removed");
            if (event_msg->dev_gone.dev_hdl == ups_device) {
                pending_close_device = ups_device;
                ups_connected = false;
                ups_device = NULL;
                need_report_descriptor = false;
                need_initial_poll = false;
                apc_hid_invalidate_metrics();

                /* Drop the parsed descriptor with the device. Keeping it would
                 * let a different UPS be decoded with the previous one's field
                 * offsets, which is the exact failure this rewrite removes. */
                pdc_map_valid = false;
                derived_poll_n = 0;
                attached_is_power_device = false;
                memset(&generic_metrics, 0, sizeof(generic_metrics));

                /* Clear the IDs too. Leaving them set made /hid report a stale
                 * VID:PID next to "power device = no", which reads as "that
                 * device is not a UPS" when it actually means nothing is
                 * plugged in. */
                attached_vid = 0;
                attached_pid = 0;

                ESP_LOGI(TAG, "❌ UPS disconnected");
            }
            break;

        default:
            ESP_LOGI(TAG, "DEBUG: Unknown event %d", event_msg->event);
            break;
    }
}

//══════════════════════════════════════════════════════════════════════════════
// THREAD SYNCHRONIZATION FOR USB TRANSFERS
//══════════════════════════════════════════════════════════════════════════════

// transfer_mutex: Prevents simultaneous interrupt + control transfers
// WHY NEEDED: The USB hardware can only handle one transfer at a time per endpoint
// - Interrupt transfers use endpoint 0x81
// - Control transfers use endpoint 0x00
// - But they share internal USB resources, so we serialize them
static SemaphoreHandle_t transfer_mutex;

// Per-transfer completion state passed via transfer->context.
// Using per-transfer state avoids stale signals from timed-out transfers and
// lets an abandoned transfer free itself safely if its late callback arrives.
typedef struct {
    bool completed;
    bool abandoned;
} usb_xfer_ctx_t;

//══════════════════════════════════════════════════════════════════════════════
// USB TRANSFER COMPLETION CALLBACK
//══════════════════════════════════════════════════════════════════════════════
// Called by ESP-IDF from task context inside usb_host_client_handle_events().
static void transfer_callback(usb_transfer_t *transfer)
{
    usb_xfer_ctx_t *ctx = (usb_xfer_ctx_t *)transfer->context;
    if (ctx == NULL) {
        return;
    }
    if (ctx->abandoned) {
        free(ctx);
        usb_host_transfer_free(transfer);
        return;
    }
    ctx->completed = true;
}

static esp_err_t usb_control_transfer_sync(uint8_t bmRequestType, uint8_t bRequest,
                                           uint16_t wValue, uint16_t wIndex,
                                           uint8_t *rx_buf, size_t rx_buf_size,
                                           size_t *actual_rx_len,
                                           usb_transfer_status_t *out_status)
{
    if (out_status) {
        *out_status = USB_TRANSFER_STATUS_ERROR;
    }
    if (actual_rx_len) {
        *actual_rx_len = 0;
    }
    if (rx_buf == NULL || rx_buf_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ups_connected || ups_device == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(transfer_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGW(TAG, "Failed to acquire transfer mutex for control transfer");
        return ESP_ERR_TIMEOUT;
    }

    if (!ups_connected || ups_device == NULL) {
        xSemaphoreGive(transfer_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    usb_xfer_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        xSemaphoreGive(transfer_mutex);
        return ESP_ERR_NO_MEM;
    }

    const size_t setup_size = sizeof(usb_setup_packet_t);
    usb_transfer_t *transfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(rx_buf_size + setup_size, 0, &transfer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to allocate control transfer: %s", esp_err_to_name(err));
        free(ctx);
        xSemaphoreGive(transfer_mutex);
        return err;
    }

    transfer->device_handle = ups_device;
    transfer->bEndpointAddress = 0x00;
    transfer->callback = transfer_callback;
    transfer->context = ctx;
    transfer->num_bytes = rx_buf_size + setup_size;
    transfer->timeout_ms = 1000;

    usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
    setup->bmRequestType = bmRequestType;
    setup->bRequest = bRequest;
    setup->wValue = wValue;
    setup->wIndex = wIndex;
    setup->wLength = rx_buf_size;

    err = usb_host_transfer_submit_control(usb_client, transfer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to submit control transfer (req=0x%02X, val=0x%04X): %s",
                 bRequest, wValue, esp_err_to_name(err));
        usb_host_transfer_free(transfer);
        free(ctx);
        xSemaphoreGive(transfer_mutex);
        return err;
    }

    const TickType_t start = xTaskGetTickCount();
    const TickType_t deadline = pdMS_TO_TICKS(2000);
    while (!ctx->completed && (xTaskGetTickCount() - start) < deadline) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(pdMS_TO_TICKS(5), &event_flags);
        usb_host_client_handle_events(usb_client, pdMS_TO_TICKS(5));
    }

    if (ctx->completed) {
        if (out_status) {
            *out_status = transfer->status;
        }
        if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
            if (transfer->actual_num_bytes >= (int)setup_size) {
                size_t data_len = (size_t)transfer->actual_num_bytes - setup_size;
                if (data_len > 0 && data_len <= rx_buf_size) {
                    memcpy(rx_buf, transfer->data_buffer + setup_size, data_len);
                    if (actual_rx_len) {
                        *actual_rx_len = data_len;
                    }
                    err = ESP_OK;
                } else {
                    err = ESP_ERR_INVALID_SIZE;
                }
            } else {
                err = ESP_ERR_INVALID_SIZE;
            }
        } else if (transfer->status == USB_TRANSFER_STATUS_STALL) {
            err = ESP_ERR_NOT_SUPPORTED;
        } else {
            err = ESP_FAIL;
        }
        usb_host_transfer_free(transfer);
        free(ctx);
    } else {
        ESP_LOGW(TAG, "⚠️ Control transfer timeout (req=0x%02X, val=0x%04X), deferring free to callback",
                 bRequest, wValue);
        ctx->abandoned = true;
        err = ESP_ERR_TIMEOUT;
    }

    xSemaphoreGive(transfer_mutex);
    return err;
}

static esp_err_t get_hid_report(uint8_t report_id, uint8_t *buffer, size_t buffer_size, size_t *actual_length)
{
    usb_transfer_status_t status = USB_TRANSFER_STATUS_ERROR;
    ESP_LOGD(TAG, "🔍 Requesting report ID 0x%02X...", report_id);

    esp_err_t err = usb_control_transfer_sync(0xA1, 0x01, (3 << 8) | report_id, HID_INTERFACE,
                                              buffer, buffer_size, actual_length, &status);
    if (err == ESP_OK) {
        ESP_LOGD(TAG, "✅ GET_REPORT 0x%02X: %d bytes", report_id, (int)*actual_length);
    } else if (err == ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGD(TAG, "⚠️  Report 0x%02X not available (STALL)", report_id);
    } else if (err == ESP_ERR_TIMEOUT) {
        ESP_LOGW(TAG, "⚠️  GET_REPORT 0x%02X timeout", report_id);
    } else {
        ESP_LOGD(TAG, "⚠️  GET_REPORT 0x%02X failed (%s, status=%d)",
                 report_id, esp_err_to_name(err), status);
    }
    return err;
}

static esp_err_t get_hid_report_descriptor(uint8_t *buffer, size_t buffer_size, size_t *actual_length)
{
    usb_transfer_status_t status = USB_TRANSFER_STATUS_ERROR;
    esp_err_t err = usb_control_transfer_sync(0x81, 0x06, (0x22 << 8) | 0, HID_INTERFACE,
                                              buffer, buffer_size, actual_length, &status);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GET_DESCRIPTOR(Report) failed (%s, status=%d)",
                 esp_err_to_name(err), status);
    }
    return err;
}

static esp_err_t get_string_descriptor(uint8_t index, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ups_device == NULL || index == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t raw[128] = {0};
    size_t raw_len = 0;
    esp_err_t err = usb_control_transfer_sync(0x80, 0x06, (0x03 << 8) | index, 0x0409,
                                              raw, sizeof(raw), &raw_len, NULL);
    if (err != ESP_OK) {
        return err;
    }

    // raw[0] = total length, raw[1] = 0x03, then UTF-16LE payload
    if (raw_len >= 4 && raw[1] == 0x03) {
        size_t avail = (raw[0] < raw_len) ? (size_t)raw[0] : raw_len;
        size_t chars = (avail > 2) ? (avail - 2) / 2 : 0;
        size_t o = 0;
        for (size_t c = 0; c < chars && o < out_size - 1; c++) {
            uint16_t wc = raw[2 + c * 2] | (raw[3 + c * 2] << 8);
            out[o++] = (wc >= 0x20 && wc < 0x7F) ? (char)wc : '?';
        }
        out[o] = '\0';
        return ESP_OK;
    }
    return ESP_ERR_INVALID_SIZE;
}

// Fetch every string index the report descriptor references.
static void fetch_identity_strings(void)
{
    static const struct {
        uint8_t index;
        apc_string_id_t slot;
        const char *label;
    } kStrings[] = {
        { 1, APC_STR_MANUFACTURER, "iManufacturer" },
        { 2, APC_STR_MODEL,        "iProduct" },
        { 3, APC_STR_SERIAL,       "iSerialNumber" },
        { 4, APC_STR_CHEMISTRY,    "iDeviceChemistry" },
        { 7, APC_STR_FIRMWARE,     "FirmwareRevision" },
    };

    for (size_t i = 0; i < sizeof(kStrings) / sizeof(kStrings[0]); i++) {
        char buf[64] = {0};
        if (get_string_descriptor(kStrings[i].index, buf, sizeof(buf)) == ESP_OK) {
            ESP_LOGI(TAG, "🏷️  String %d (%s) = \"%s\"",
                     kStrings[i].index, kStrings[i].label, buf);
            apc_hid_set_string(kStrings[i].slot, buf);
        } else {
            ESP_LOGW(TAG, "🏷️  String %d (%s) unavailable",
                     kStrings[i].index, kStrings[i].label);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// Read HID report from interrupt endpoint
static esp_err_t read_hid_report(uint8_t *buffer, size_t buffer_size, size_t *actual_length)
{
    if (buffer == NULL || buffer_size == 0 || actual_length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ups_connected || ups_device == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(transfer_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGW(TAG, "Failed to acquire transfer mutex for interrupt read");
        return ESP_ERR_TIMEOUT;
    }

    usb_device_handle_t dev_hdl = ups_device;
    if (!ups_connected || dev_hdl == NULL) {
        xSemaphoreGive(transfer_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    usb_xfer_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        xSemaphoreGive(transfer_mutex);
        return ESP_ERR_NO_MEM;
    }

    usb_transfer_t *transfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(buffer_size, 0, &transfer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to allocate transfer: %s", esp_err_to_name(err));
        free(ctx);
        xSemaphoreGive(transfer_mutex);
        return err;
    }

    transfer->device_handle = dev_hdl;
    transfer->bEndpointAddress = HID_INTERRUPT_IN_EP;
    transfer->callback = transfer_callback;
    transfer->context = ctx;
    transfer->num_bytes = buffer_size;
    transfer->timeout_ms = 1000;

    err = usb_host_transfer_submit(transfer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to submit transfer: %s", esp_err_to_name(err));
        usb_host_transfer_free(transfer);
        free(ctx);
        xSemaphoreGive(transfer_mutex);
        return err;
    }

    ESP_LOGD(TAG, "⏳ Waiting for transfer completion (endpoint 0x%02X)...", HID_INTERRUPT_IN_EP);

    // Pump both lib and client events so disconnect events and completion callbacks both arrive.
    const TickType_t start = xTaskGetTickCount();
    const TickType_t deadline = pdMS_TO_TICKS(1000);
    while (!ctx->completed && (xTaskGetTickCount() - start) < deadline) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(pdMS_TO_TICKS(5), &event_flags);
        usb_host_client_handle_events(usb_client, pdMS_TO_TICKS(5));
    }

    if (ctx->completed) {
        ESP_LOGD(TAG, "🔔 Transfer callback fired, status=%d", transfer->status);

        if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
            size_t n = (transfer->actual_num_bytes > 0) ? (size_t)transfer->actual_num_bytes : 0;
            if (n > buffer_size) {
                n = buffer_size;
            }
            *actual_length = n;
            if (n > 0) {
                memcpy(buffer, transfer->data_buffer, n);
                ESP_LOGI(TAG, "✅ HID report received: %d bytes", (int)*actual_length);
                ESP_LOG_BUFFER_HEX_LEVEL(TAG, buffer, (*actual_length < 16) ? *actual_length : 16, ESP_LOG_INFO);
            }
            err = ESP_OK;
        } else if (transfer->status == USB_TRANSFER_STATUS_TIMED_OUT) {
            ESP_LOGD(TAG, "⏱️  Transfer timed out (USB level) - device not sending data");
            err = ESP_ERR_TIMEOUT;
        } else if (transfer->status == USB_TRANSFER_STATUS_STALL) {
            ESP_LOGW(TAG, "⚠️  Transfer stalled - endpoint may not be ready");
            err = ESP_FAIL;
        } else if (transfer->status == USB_TRANSFER_STATUS_ERROR) {
            ESP_LOGW(TAG, "❌ Transfer error");
            err = ESP_FAIL;
        } else if (transfer->status == USB_TRANSFER_STATUS_NO_DEVICE ||
                   transfer->status == USB_TRANSFER_STATUS_CANCELED) {
            ESP_LOGW(TAG, "❌ Device disconnected or transfer canceled");
            err = ESP_ERR_TIMEOUT;
        } else {
            ESP_LOGW(TAG, "❌ Transfer failed with unknown status: %d", transfer->status);
            err = ESP_FAIL;
        }

        usb_host_transfer_free(transfer);
        free(ctx);
    } else {
        // Cancel the in-flight interrupt URB on EP 0x81 cleanly before freeing.
        if (ups_connected && ups_device == dev_hdl) {
            usb_host_endpoint_halt(dev_hdl, HID_INTERRUPT_IN_EP);
            usb_host_endpoint_flush(dev_hdl, HID_INTERRUPT_IN_EP);
            usb_host_endpoint_clear(dev_hdl, HID_INTERRUPT_IN_EP);
        }

        const TickType_t drain_start = xTaskGetTickCount();
        const TickType_t drain_limit = pdMS_TO_TICKS(500);
        while (!ctx->completed && (xTaskGetTickCount() - drain_start) < drain_limit) {
            uint32_t event_flags = 0;
            usb_host_lib_handle_events(pdMS_TO_TICKS(5), &event_flags);
            usb_host_client_handle_events(usb_client, pdMS_TO_TICKS(5));
        }

        if (ctx->completed) {
            usb_host_transfer_free(transfer);
            free(ctx);
        } else {
            ESP_LOGW(TAG, "⚠️  Interrupt transfer cancel still pending, deferring free to callback");
            ctx->abandoned = true;
        }
        err = ESP_ERR_TIMEOUT;
    }

    xSemaphoreGive(transfer_mutex);
    return err;
}

esp_err_t usb_host_init(void)
{
    ESP_LOGI(TAG, "DEBUG: usb_host_init() called");
    ESP_LOGI(TAG, "🚀 Initializing USB Host for APC UPS");
    ESP_LOGW(TAG, "⚠️ Note: Many ESP32-S3 dev boards don't expose USB OTG pins");

    // Create transfer mutex to serialize transfers
    transfer_mutex = xSemaphoreCreateMutex();
    if (transfer_mutex == NULL) {
        ESP_LOGE(TAG, "❌ Failed to create transfer mutex");
        return ESP_FAIL;
    }

    // Install USB Host library
    ESP_LOGI(TAG, "DEBUG: Installing USB Host library");
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };

    esp_err_t ret = usb_host_install(&host_config);
    ESP_LOGI(TAG, "DEBUG: usb_host_install returned: 0x%x", ret);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to install USB host: %s", esp_err_to_name(ret));
        ESP_LOGW(TAG, "💡 Your board may not support USB OTG on external pins");
        ESP_LOGW(TAG, "📝 Continuing with simulated data...");
        return ret;
    }

    // Register USB host client
    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = usb_host_client_event_cb,
            .callback_arg = NULL
        }
    };

    ret = usb_host_client_register(&client_config, &usb_client);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "❌ Failed to register USB client: %s", esp_err_to_name(ret));
        ESP_LOGW(TAG, "💡 USB OTG not available on this board");
        usb_host_uninstall();
        return ret;
    }

    ESP_LOGI(TAG, "✅ USB Host initialized successfully");
    ESP_LOGI(TAG, "🔍 Waiting for APC UPS (VID=%04X, PID=%04X or %04X)", APC_VID, APC_PID_BACKUPS, APC_PID_SMARTUPS);

    return ESP_OK;
}

//══════════════════════════════════════════════════════════════════════════════
// GENERIC DECODE (shadow)
//══════════════════════════════════════════════════════════════════════════════

// Adapter so ups_map can resolve string indices without knowing about USB.
static bool ups_string_fetch(uint8_t index, char *out, size_t out_size, void *ctx)
{
    (void)ctx;
    return get_string_descriptor(index, out, out_size) == ESP_OK;
}

/*
 * Decode one report through the descriptor-driven path, into a separate
 * ups_metrics_t. Nothing published reads this yet: while shadow mode is on it
 * exists so /hid can show both decodes side by side, and MQTT keeps using
 * apc_hid_parser until the two are shown to agree on a live board.
 */
static void generic_decode(uint8_t report_id, const uint8_t *buf, size_t len, uint8_t type)
{
    if (!pdc_map_valid || buf == NULL || len == 0) return;

    // When the descriptor uses Report IDs, buf[0] is the ID and the payload follows.
    // Otherwise the entire buffer is the payload for report ID 0.
    const uint8_t *payload = pdc_map.uses_report_ids ? (buf + 1) : buf;
    size_t payload_len = pdc_map.uses_report_ids ? (len - 1) : len;
    uint8_t rid = pdc_map.uses_report_ids ? report_id : 0;
    if (payload_len == 0) return;

    ups_map_apply(&pdc_map, rid, type, payload, payload_len,
                  &generic_metrics, ups_string_fetch, NULL);
}

const ups_metrics_t *usb_ups_generic_metrics(void)
{
    return pdc_map_valid ? &generic_metrics : NULL;
}

const hid_pdc_map_t *usb_ups_pdc_map(void)
{
    return pdc_map_valid ? &pdc_map : NULL;
}

void usb_ups_attached_ids(uint16_t *vid, uint16_t *pid, bool *is_power_device)
{
    if (vid) *vid = attached_vid;
    if (pid) *pid = attached_pid;
    if (is_power_device) *is_power_device = attached_is_power_device;
}

void usb_host_task(void *arg)
{
    ESP_LOGI(TAG, "📡 USB Host task started");
    ESP_LOGI(TAG, "DEBUG: Polling for USB events every 100ms");

    uint8_t report_buffer[64];
    size_t report_len;
    int error_count = 0;
    const int MAX_ERRORS = 10;
    int loop_count = 0;
    int poll_cycle = 0;
    int64_t last_poll_us = 0;

    // Report IDs to actively poll (verified from NUT explore output)
    // These are Feature Reports that MUST be polled, NOT sent via interrupt
    // Organized by category for clarity
    const uint8_t poll_reports[] = {
        // === CRITICAL REAL-TIME METRICS (poll every cycle) ===
        0x09,  // Battery voltage (UPS.PowerSummary.Voltage) - 16-bit, /100 for V
        0x31,  // Input voltage (UPS.Input.Voltage) - 16-bit
        0x50,  // Load percentage (UPS.PowerConverter.PercentLoad) - 8-bit

        // === BATTERY INFORMATION ===
        0x08,  // Battery nominal voltage (UPS.PowerSummary.ConfigVoltage) - 16-bit (12V)
        0x0E,  // Full charge capacity (100% - not used, just logged)
        0x0F,  // Battery charge warning threshold (50%)
        0x11,  // Battery charge low threshold (UPS.PowerSummary.RemainingCapacityLimit = 10%)
        0x24,  // Battery runtime low threshold (UPS.Battery.RemainingTimeLimit = 120s)
        0x17,  // Reboot timer (120s)
        0x03,  // Battery chemistry type (reports code 4 = NiMH)
        0x07,  // UPS manufacture date (days since reference = 21690)
        0x20,  // Battery manufacture date (days since reference = 21690)

        // === INPUT POWER CONFIGURATION ===
        0x30,  // Input nominal voltage (UPS.Input.ConfigVoltage) - 8-bit (120V)
        0x32,  // Low voltage transfer point (88V)
        0x33,  // High voltage transfer point (139V)
        0x34,  // Input sensitivity adjustment
        0x35,  // Input sensitivity (low/medium/high)
        0x36,  // Input frequency (50/60Hz)

        // === UPS CONFIGURATION ===
        0x52,  // Real power nominal (600W)
        0x15,  // Shutdown timer (-1 = not active)
        0x18,  // Beeper status / AudibleAlarmControl (1=disabled,2=enabled,3=muted)
        0x21,  // Self-test result (Power page 0x58 Test)
        0x40,  // APCDelayBeforeReboot (vendor 0xFF86:0x7C)
        0x41,  // APCDelayBeforeShutdown (vendor 0xFF86:0x7D)
    };
    const int num_poll_reports = sizeof(poll_reports) / sizeof(poll_reports[0]);

    while (1) {
        loop_count++;

        // Log every 50 loops (5 seconds) to show task is alive
        if (loop_count % 50 == 0) {
            ESP_LOGI(TAG, "DEBUG: USB task alive, loop %d, UPS connected: %d", loop_count, ups_connected);
        }

        // CRITICAL: Handle USB host LIBRARY events first (device connection/disconnection)
        uint32_t event_flags;
        esp_err_t err = usb_host_lib_handle_events(pdMS_TO_TICKS(10), &event_flags);
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "⚠️ USB lib event error: %s", esp_err_to_name(err));
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            ESP_LOGW(TAG, "⚠️ No USB clients registered");
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGI(TAG, "DEBUG: All devices freed");
        }

        // Handle USB host CLIENT events (our callback)
        err = usb_host_client_handle_events(usb_client, pdMS_TO_TICKS(10));

        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            error_count++;
            ESP_LOGW(TAG, "⚠️ USB client event error (%d/%d): %s",
                     error_count, MAX_ERRORS, esp_err_to_name(err));

            if (error_count >= MAX_ERRORS) {
                ESP_LOGE(TAG, "❌ USB Host failed too many times, disabling USB host");
                ESP_LOGE(TAG, "💡 Hint: This board may not support USB OTG on external pins");
                ESP_LOGE(TAG, "📝 Using simulated UPS data only");
                vTaskDelete(NULL);  // Kill this task
                return;
            }

            vTaskDelay(pdMS_TO_TICKS(1000));  // Back off on errors
            continue;
        } else if (err == ESP_OK) {
            error_count = 0;  // Reset error count on success
            ESP_LOGI(TAG, "DEBUG: USB client event received (not timeout)");
        }

        // Release interface and close handle in task context after DEV_GONE
        if (pending_close_device != NULL) {
            uint32_t drain_flags = 0;
            usb_host_lib_handle_events(0, &drain_flags);
            usb_host_client_handle_events(usb_client, 0);
            if (interface_claimed) {
                esp_err_t rel_err = usb_host_interface_release(usb_client, pending_close_device, HID_INTERFACE);
                if (rel_err == ESP_OK || rel_err == ESP_ERR_NOT_FOUND) {
                    interface_claimed = false;
                }
            }
            if (!interface_claimed) {
                esp_err_t cls_err = usb_host_device_close(usb_client, pending_close_device);
                if (cls_err == ESP_OK || cls_err == ESP_ERR_NOT_FOUND) {
                    pending_close_device = NULL;
                }
            }
        }

        // If UPS is connected, try to read HID reports
        if (ups_connected && ups_device != NULL) {
            // One-shot: grab the device's own report descriptor so /hid can show
            // the real bit layout instead of the parser's assumed one.
            if (need_report_descriptor) {
                need_report_descriptor = false;
                static uint8_t desc[HID_DBG_DESC_MAX];
                size_t desc_len = 0;
                if (get_hid_report_descriptor(desc, sizeof(desc), &desc_len) == ESP_OK) {
                    ESP_LOGI(TAG, "📄 HID report descriptor: %d bytes", (int)desc_len);
                    hid_debug_set_descriptor(desc, desc_len);

                    // The admission test proper: parse the descriptor and see
                    // whether the device claims to be a power device at all.
                    pdc_map_valid = hid_pdc_parse(desc, desc_len, &pdc_map);
                    if (!pdc_map_valid) {
                        ESP_LOGW(TAG, "📄 report descriptor did not parse; generic decode off");
                    } else {
                        ESP_LOGI(TAG, "📄 parsed %d fields, power page %s%s",
                                 pdc_map.count,
                                 pdc_map.has_power_page ? "YES" : "NO",
                                 pdc_map.truncated ? " (TRUNCATED)" : "");
                        attached_is_power_device = pdc_map.has_power_page;

                        if (!ups_map_is_usable(&pdc_map)) {
                            /* Not a UPS. Common case: a Cypress USB-to-serial
                             * bridge (VID 0x0665), which enumerates as HID but
                             * carries Megatec/Q1 ASCII rather than any Power
                             * Device data. Nothing here can decode that, so let
                             * it go rather than poll it forever. The VID/PID and
                             * descriptor stay visible on /hid for identification. */
                            ESP_LOGW(TAG, "🔌 %04X:%04X is a HID device but not a UPS "
                                          "(no Power Device page); releasing",
                                     attached_vid, attached_pid);
                            if (interface_claimed) {
                                usb_host_interface_release(usb_client, ups_device, HID_INTERFACE);
                                interface_claimed = false;
                            }
                            usb_host_device_close(usb_client, ups_device);
                            ups_device = NULL;
                            ups_connected = false;
                            derived_poll_n = 0;
                            continue;
                        }

                        // Poll what this device actually offers, instead of a
                        // list transcribed from one APC's NUT exploration.
                        derived_poll_n = ups_map_feature_report_ids(
                            &pdc_map, derived_poll, (int)sizeof(derived_poll));
                        ESP_LOGI(TAG, "🔄 derived %d feature report IDs from the descriptor",
                                 derived_poll_n);
                    }
                } else {
                    ESP_LOGW(TAG, "📄 HID report descriptor unavailable");
                    pdc_map_valid = false;
                    derived_poll_n = 0;
                }
                if (ups_connected && ups_device != NULL) {
                    fetch_identity_strings();
                    need_initial_poll = true;
                }
            }

            if (!ups_connected || ups_device == NULL) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }

            // Passive: Read interrupt transfers (UPS sends automatically)
            err = read_hid_report(report_buffer, sizeof(report_buffer), &report_len);

            if (err == ESP_OK && report_len > 0) {
                uint8_t report_id = (pdc_map_valid && !pdc_map.uses_report_ids) ? 0 : report_buffer[0];

                ESP_LOGD(TAG, "📥 HID Report ID: 0x%02X, Length: %d", report_id, report_len);

                hid_debug_record(report_id, report_buffer, report_len, HID_DBG_SRC_INTERRUPT);

                // Parse the report
                apc_hid_parse_report(report_id, report_buffer, report_len, NULL);
                generic_decode(report_id, report_buffer, report_len, HID_PDC_INPUT);
            }

            // Poll immediately after enumeration, then every CONFIG_UPS_POLL_INTERVAL_MS
            int64_t now_us = esp_timer_get_time();
            if (ups_connected && ups_device != NULL &&
                (need_initial_poll ||
                 (now_us - last_poll_us) >= (int64_t)CONFIG_UPS_POLL_INTERVAL_MS * 1000LL)) {
                need_initial_poll = false;
                last_poll_us = now_us;
                /* Prefer the list derived from this device's own descriptor.
                 * The hardcoded APC list stays as a fallback for the case where
                 * the descriptor could not be read or parsed, so a device that
                 * worked before still works. */
                const uint8_t *active_list = (derived_poll_n > 0) ? derived_poll : poll_reports;
                int active_count = (derived_poll_n > 0) ? derived_poll_n : num_poll_reports;

                ESP_LOGI(TAG, "🔄 Active polling cycle %d: Requesting %d reports (%s)...",
                         poll_cycle++, active_count,
                         (derived_poll_n > 0) ? "from descriptor" : "hardcoded fallback");

                for (int i = 0; i < active_count; i++) {
                    if (!ups_connected || ups_device == NULL) {
                        break;
                    }
                    uint8_t report_id = active_list[i];
                    err = get_hid_report(report_id, report_buffer, sizeof(report_buffer), &report_len);

                    if (err == ESP_OK && report_len > 0) {
                        hid_debug_record(report_id, report_buffer, report_len, HID_DBG_SRC_FEATURE);

                        // Parse the polled report
                        apc_hid_parse_report(report_id, report_buffer, report_len, NULL);
                        generic_decode(report_id, report_buffer, report_len, HID_PDC_FEATURE);
                    }

                    // Small delay between polls to avoid overwhelming UPS
                    vTaskDelay(pdMS_TO_TICKS(20));
                }

                ESP_LOGI(TAG, "✅ Polling cycle %d complete", poll_cycle - 1);
            }
        }

        // Small delay
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

bool usb_ups_is_connected(void)
{
    return ups_connected;
}
