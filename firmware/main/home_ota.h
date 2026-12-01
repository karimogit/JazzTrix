#ifndef HOME_OTA_H
#define HOME_OTA_H

#include "cJSON.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

void home_ota_init(void);

/* Query GitHub Releases for the latest version and JazzTrix.bin asset URL. */
esp_err_t home_ota_check(bool *available, char *latest_out, size_t latest_cap,
                         char *url_out, size_t url_cap);

/* Start downloading and flashing the cached newer release in a worker task. */
esp_err_t home_ota_start(bool from_auto);

/* Non-blocking trigger (e.g. hardware triple-tap): check GitHub and install if newer. */
void home_ota_update_now(void);

/* Periodic hook called from the network task for daily auto-updates. */
void home_ota_auto_tick(void);

/* JSON snapshot: { running, available, latest, asset_url, state, message, auto_update, last_check }. */
cJSON *home_ota_status_json(void);

#endif
