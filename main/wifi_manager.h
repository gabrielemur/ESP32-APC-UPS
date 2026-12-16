#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* Max STA association attempts before we give up and fall back to the portal. */
#define WIFI_MAX_RETRY 10

/* Default esp_netif SoftAP address; the portal and DNS hijack both use it. */
#define PORTAL_IP_STR "192.168.4.1"

/* Bring up netifs, the event loop and the WiFi driver. Call once, before either
 * wifi_connect_sta() or wifi_start_portal(). */
esp_err_t wifi_manager_init(void);

/* Join an existing network. Until the first successful join, retries
 * WIFI_MAX_RETRY times and then reports failure through wifi_wait_connected(),
 * so boot can fall back to the portal. After the first join, a lost connection
 * is retried forever with a 1 s to 60 s backoff. */
esp_err_t wifi_connect_sta(const char *ssid, const char *password);

/* Blocks until associated + DHCP, or until the retry budget is spent. */
esp_err_t wifi_wait_connected(uint32_t timeout_ms);

/* Open SoftAP ("APC-XXXX") + catch-all DNS so the config page is reachable at
 * http://192.168.4.1/ . Used when there is no saved config, or when joining fails. */
esp_err_t wifi_start_portal(void);

/* Temporarily drop WiFi power save so a bulk transfer runs at full rate.
 * Used around OTA: WIFI_PS_MIN_MODEM sleeps between DTIM beacons, which caps
 * throughput at tens of KB/s and makes a ~1MB upload crawl or time out.
 * Costs roughly 40-80mA while boosted, so keep the window short and always
 * pair the calls. */
void wifi_power_save_boost(bool on);
void wifi_set_ps_none(bool disable_ps);

bool        wifi_is_connected(void);
bool        wifi_portal_active(void);
int         wifi_portal_client_count(void);
const char *wifi_portal_ssid(void);
bool        wifi_get_ip_str(char *buf, size_t buf_size);
bool        wifi_get_rssi(int *rssi_out);

/* Nearby networks as a JSON array of objects, strongest first, one entry per
 * SSID: [{"s":"home","r":-54,"o":false},...] where s=SSID, r=RSSI (dBm),
 * o=open network. Never NULL; "[]" if the scan found nothing or could not run.
 *
 * In portal mode the list is captured ONCE by wifi_start_portal(), before the
 * SoftAP begins serving, and this only hands back that cached string. Scanning
 * on demand while the portal is up is avoided because the shared radio would
 * leave the AP channel and drop the client. In STA mode, wifi_scan_now()
 * refreshes the cache on demand. */
const char *wifi_scan_json(void);
void        wifi_scan_json_copy(char *dst, size_t dst_size);
esp_err_t   wifi_scan_now(void);

/* Kept for source compatibility: init + connect in one call. */
esp_err_t wifi_init_sta(const char *ssid, const char *password);

#endif // WIFI_MANAGER_H
