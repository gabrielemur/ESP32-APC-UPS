#ifndef MDNS_MANAGER_H
#define MDNS_MANAGER_H

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

/* Fill dst with the default Friendly Name: "UPS-XXXX" (last 4 uppercase hex digits of MAC). */
void mdns_default_friendly_name(char *dst, size_t dst_size);

/* Normalize a string into a DNS/mDNS label (RFC 1123):
 * lowercase, removes spaces and unsupported chars (keeps only a-z, 0-9, '-'),
 * trims leading/trailing '-', max 63 characters. */
void mdns_sanitize_hostname(char *dst, size_t dst_size, const char *src);

/* Resolve the effective mDNS hostname from optional override, friendly name,
 * and MAC-derived default ("ups-xxxx"). Always produces a non-empty valid label
 * when dst_size >= 2. */
void mdns_resolve_hostname(char *dst, size_t dst_size,
                           const char *mdns_hostname, const char *device_name);

/* Start, reconfigure, or stop mDNS and update the STA netif hostname. */
esp_err_t mdns_manager_apply(bool enabled, const char *mdns_hostname, const char *device_name);

/* Stop mDNS if currently active. */
void mdns_manager_stop(void);

/* Return the active mDNS hostname (without .local), or "" if disabled. */
const char *mdns_manager_get_hostname(void);

/* Return true if mDNS is currently active. */
bool mdns_manager_is_active(void);

#endif // MDNS_MANAGER_H
