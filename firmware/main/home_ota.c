#include "home_ota.h"
#include "home_jazz.h"
#include "home_runtime.h"
#include "jazztrix_product.h"
#include "jazztrix_settings.h"

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "home_ota";

#define OTA_MAX_JSON_BYTES (64U * 1024U)
#define OTA_CHECK_INTERVAL_S INT64_C(86400)
#define OTA_MIN_VALID_EPOCH INT64_C(1704067200) /* 2024-01-01T00:00:00Z */
#define OTA_URL_MAX 512
#define OTA_VER_MAX 32
#define OTA_ERR_MAX 128

typedef enum {
    OTA_IDLE = 0,
    OTA_CHECKING,
    OTA_UPDATING,
    OTA_FAILED,
} ota_phase_t;

static SemaphoreHandle_t ota_mu;
static ota_phase_t phase = OTA_IDLE;
static bool ota_trigger_active;
static char cached_latest[OTA_VER_MAX];
static char cached_url[OTA_URL_MAX];
static bool cached_available;
static int64_t last_check_epoch;
static char last_error[OTA_ERR_MAX];

static void ota_lock(void)
{
    if (!ota_mu)
        ota_mu = xSemaphoreCreateMutex();
    if (ota_mu)
        xSemaphoreTake(ota_mu, portMAX_DELAY);
}

static void ota_unlock(void)
{
    if (ota_mu)
        xSemaphoreGive(ota_mu);
}

static const char *phase_name(ota_phase_t p)
{
    switch (p) {
    case OTA_CHECKING:
        return "checking";
    case OTA_UPDATING:
        return "updating";
    case OTA_FAILED:
        return "failed";
    default:
        return "idle";
    }
}

static bool parse_semver(const char *s, int *maj, int *min, int *pat)
{
    if (!s || !*s)
        return false;
    if (*s == 'v' || *s == 'V')
        s++;
    int v[3] = {0, 0, 0};
    for (int part = 0; part < 3; part++) {
        if (!isdigit((unsigned char)*s))
            return false;
        int n = 0;
        while (isdigit((unsigned char)*s)) {
            if (n > 100000)
                return false;
            n = n * 10 + (*s - '0');
            s++;
        }
        v[part] = n;
        if (part < 2) {
            if (*s != '.')
                return false;
            s++;
        }
    }
    *maj = v[0];
    *min = v[1];
    *pat = v[2];
    return true;
}

static bool is_newer_version(const char *running, const char *candidate)
{
    int r0, r1, r2, c0, c1, c2;
    if (!parse_semver(running, &r0, &r1, &r2) || !parse_semver(candidate, &c0, &c1, &c2))
        return false;
    if (c0 != r0)
        return c0 > r0;
    if (c1 != r1)
        return c1 > r1;
    return c2 > r2;
}

static int64_t load_last_check(void)
{
    nvs_handle_t h;
    int64_t val = 0;
    if (nvs_open_from_partition("home_nvs", "ota", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i64(h, "ota_last", &val) != ESP_OK)
            val = 0;
        nvs_close(h);
    }
    return val;
}

static void save_last_check(int64_t epoch)
{
    if (epoch < OTA_MIN_VALID_EPOCH)
        return;
    nvs_handle_t h;
    if (nvs_open_from_partition("home_nvs", "ota", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_i64(h, "ota_last", epoch) == ESP_OK)
            nvs_commit(h);
        nvs_close(h);
    }
}

void home_ota_init(void)
{
    if (!ota_mu)
        ota_mu = xSemaphoreCreateMutex();
    int64_t saved = load_last_check();
    ota_lock();
    last_check_epoch = saved;
    ota_unlock();
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool overflow;
} http_buf_t;

static esp_err_t release_http_event(esp_http_client_event_t *evt)
{
    http_buf_t *b = (http_buf_t *)evt->user_data;
    if (!b || evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0)
        return ESP_OK;
    if (b->overflow)
        return ESP_OK;
    size_t need = b->len + (size_t)evt->data_len + 1U;
    if (need > OTA_MAX_JSON_BYTES) {
        b->overflow = true;
        return ESP_FAIL;
    }
    if (need > b->cap) {
        size_t next = b->cap ? b->cap * 2U : 4096U;
        while (next < need)
            next *= 2U;
        if (next > OTA_MAX_JSON_BYTES)
            next = OTA_MAX_JSON_BYTES;
        char *grown = realloc(b->buf, next);
        if (!grown) {
            b->overflow = true;
            return ESP_ERR_NO_MEM;
        }
        b->buf = grown;
        b->cap = next;
    }
    memcpy(b->buf + b->len, evt->data, (size_t)evt->data_len);
    b->len += (size_t)evt->data_len;
    b->buf[b->len] = '\0';
    return ESP_OK;
}

esp_err_t home_ota_check(bool *available, char *latest_out, size_t latest_cap,
                         char *url_out, size_t url_cap)
{
    if (available)
        *available = false;
    if (latest_out && latest_cap)
        latest_out[0] = '\0';
    if (url_out && url_cap)
        url_out[0] = '\0';

    ota_lock();
    if (phase == OTA_UPDATING) {
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    phase = OTA_CHECKING;
    last_error[0] = '\0';
    ota_unlock();

    http_buf_t body = {0};
    esp_http_client_config_t cfg = {
        .url = JAZZTRIX_OTA_RELEASES_URL,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = JAZZTRIX_HTTP_UA,
        .max_redirection_count = 5,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .event_handler = release_http_event,
        .user_data = &body,
    };

    esp_err_t err = ESP_FAIL;
    char err_msg[OTA_ERR_MAX] = "Update check failed";
    char found_ver[OTA_VER_MAX] = {0};
    char found_url[OTA_URL_MAX] = {0};
    bool found_avail = false;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        snprintf(err_msg, sizeof err_msg, "HTTP client init failed");
        err = ESP_ERR_NO_MEM;
    } else {
        esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
        err = esp_http_client_perform(client);
        int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        esp_http_client_cleanup(client);
        if (err != ESP_OK) {
            snprintf(err_msg, sizeof err_msg, "GitHub request failed (%s)", esp_err_to_name(err));
        } else if (body.overflow || !body.buf || body.len == 0) {
            snprintf(err_msg, sizeof err_msg, "Release response too large or empty");
            err = ESP_ERR_INVALID_SIZE;
        } else if (status != 200) {
            snprintf(err_msg, sizeof err_msg, "GitHub HTTP %d", status);
            err = ESP_FAIL;
        } else {
            cJSON *root = cJSON_ParseWithLength(body.buf, body.len);
            if (!root) {
                snprintf(err_msg, sizeof err_msg, "Invalid release JSON");
                err = ESP_FAIL;
            } else {
                cJSON *tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
                cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
                if (!cJSON_IsString(tag) || !tag->valuestring || !tag->valuestring[0]) {
                    snprintf(err_msg, sizeof err_msg, "Missing release tag");
                    err = ESP_FAIL;
                } else {
                    const char *raw_tag = tag->valuestring;
                    if (*raw_tag == 'v' || *raw_tag == 'V')
                        raw_tag++;
                    snprintf(found_ver, sizeof found_ver, "%s", raw_tag);

                    if (cJSON_IsArray(assets)) {
                        cJSON *a = NULL;
                        cJSON_ArrayForEach(a, assets)
                        {
                            cJSON *name = cJSON_GetObjectItemCaseSensitive(a, "name");
                            cJSON *dl = cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
                            if (cJSON_IsString(name) && name->valuestring &&
                                strcmp(name->valuestring, JAZZTRIX_OTA_ASSET) == 0 &&
                                cJSON_IsString(dl) && dl->valuestring &&
                                strncmp(dl->valuestring, "https://", 8) == 0) {
                                snprintf(found_url, sizeof found_url, "%s", dl->valuestring);
                                break;
                            }
                        }
                    }

                    const char *running = esp_app_get_description()->version;
                    if (!found_url[0]) {
                        snprintf(err_msg, sizeof err_msg, "Release has no %s asset",
                                 JAZZTRIX_OTA_ASSET);
                        err = ESP_ERR_NOT_FOUND;
                    } else {
                        found_avail = is_newer_version(running, found_ver);
                        err = ESP_OK;
                    }
                }
                cJSON_Delete(root);
            }
        }
    }
    free(body.buf);

    int64_t now = (int64_t)time(NULL);
    if (err == ESP_OK && now >= OTA_MIN_VALID_EPOCH)
        save_last_check(now);

    ota_lock();
    if (err == ESP_OK) {
        snprintf(cached_latest, sizeof cached_latest, "%s", found_ver);
        snprintf(cached_url, sizeof cached_url, "%s", found_url);
        cached_available = found_avail;
        if (now >= OTA_MIN_VALID_EPOCH)
            last_check_epoch = now;
        last_error[0] = '\0';
        if (phase == OTA_CHECKING)
            phase = OTA_IDLE;
    } else {
        snprintf(last_error, sizeof last_error, "%s", err_msg);
        if (phase == OTA_CHECKING)
            phase = OTA_FAILED;
    }
    ota_unlock();

    if (err == ESP_OK) {
        if (available)
            *available = found_avail;
        if (latest_out && latest_cap)
            snprintf(latest_out, latest_cap, "%s", found_ver);
        if (url_out && url_cap)
            snprintf(url_out, url_cap, "%s", found_url);
        ESP_LOGI(TAG, "Check complete: running=%s latest=%s available=%d",
                 esp_app_get_description()->version, found_ver, found_avail ? 1 : 0);
    } else {
        ESP_LOGW(TAG, "Check failed: %s", err_msg);
    }
    return err;
}

static bool quiesce_for_ota(void)
{
    /* Paint the OTA status card on e-paper before entering maintenance mode. */
    home_lock();
    home_runtime.ota_screen = true;
    home_runtime.ota_screen_drawn = false;
    home_runtime.dirty = true;
    home_runtime.force_show = true;
    home_runtime.request_id++;
    home_unlock();
    home_loop_poke();

    home_radio_stop_all();

    int64_t screen_deadline = esp_timer_get_time() + INT64_C(35000000);
    while (esp_timer_get_time() < screen_deadline) {
        home_lock();
        bool drawn = home_runtime.ota_screen_drawn;
        int disp_phase = home_runtime.phase;
        home_unlock();
        if (drawn || disp_phase == 3)
            break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    home_lock();
    home_runtime.maintenance = true;
    home_runtime.request_id++;
    home_unlock();
    home_loop_poke();

    int64_t deadline = esp_timer_get_time() + INT64_C(55000000);
    bool ready = false;
    do {
        home_lock();
        ready = home_runtime.phase == 0 && !home_runtime.source_active &&
                !home_runtime.api_active && !home_radio_busy();
        home_unlock();
        if (!ready)
            vTaskDelay(pdMS_TO_TICKS(100));
    } while (!ready && esp_timer_get_time() < deadline);

    return ready;
}

static esp_err_t perform_ota(const char *url)
{
    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 600000,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = JAZZTRIX_HTTP_UA,
        .max_redirection_count = 5,
        .buffer_size_tx = 2048,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };
    return esp_https_ota(&ota_cfg);
}

static void ota_worker(void *arg)
{
    (void)arg;
    char url[OTA_URL_MAX];
    ota_lock();
    snprintf(url, sizeof url, "%s", cached_url);
    ota_unlock();

    ESP_LOGI(TAG, "Starting OTA from %s", url);

    char err_msg[OTA_ERR_MAX] = {0};
    esp_err_t err = ESP_FAIL;

    if (!quiesce_for_ota()) {
        snprintf(err_msg, sizeof err_msg, "Device busy; could not quiesce for update");
        ESP_LOGE(TAG, "%s", err_msg);
    } else {
        err = perform_ota(url);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "OTA update succeeded; restarting");
            vTaskDelay(pdMS_TO_TICKS(250));
            esp_restart();
        }
        snprintf(err_msg, sizeof err_msg, "OTA failed (%s)", esp_err_to_name(err));
        ESP_LOGE(TAG, "%s", err_msg);
    }

    ota_lock();
    snprintf(last_error, sizeof last_error, "%s", err_msg);
    phase = OTA_FAILED;
    ota_unlock();

    home_lock();
    home_runtime.ota_screen = false;
    home_runtime.ota_screen_drawn = false;
    home_runtime.maintenance = false;
    home_runtime.dirty = true;
    home_runtime.force_show = true;
    home_runtime.request_id++;
    home_unlock();
    home_loop_poke();

    vTaskDelete(NULL);
}

esp_err_t home_ota_start(bool from_auto)
{
    home_lock();
    bool online = home_runtime.online;
    bool maint = home_runtime.maintenance;
    home_unlock();
    if (!online)
        return ESP_ERR_INVALID_STATE;
    if (maint)
        return ESP_ERR_INVALID_STATE;

    ota_lock();
    if (phase == OTA_UPDATING) {
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (!cached_available || !cached_url[0]) {
        ota_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    phase = OTA_UPDATING;
    last_error[0] = '\0';
    ota_unlock();

    if (xTaskCreate(ota_worker, "home_ota", 12288, NULL, 5, NULL) != pdPASS) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "Could not start OTA worker");
        phase = OTA_FAILED;
        ota_unlock();
        ESP_LOGE(TAG, "Failed to create OTA worker task (auto=%d)", from_auto ? 1 : 0);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void ota_trigger_task(void *arg)
{
    (void)arg;
    home_lock();
    bool online = home_runtime.online;
    bool maint = home_runtime.maintenance;
    home_unlock();

    if (online && !maint) {
        bool avail = false;
        if (home_ota_check(&avail, NULL, 0, NULL, 0) == ESP_OK && avail)
            home_ota_start(false);
    } else {
        ESP_LOGW(TAG, "Hardware OTA trigger skipped (online=%d maintenance=%d)", online ? 1 : 0,
                 maint ? 1 : 0);
    }

    ota_lock();
    ota_trigger_active = false;
    ota_unlock();
    vTaskDelete(NULL);
}

void home_ota_update_now(void)
{
    ota_lock();
    if (ota_trigger_active || phase == OTA_UPDATING || phase == OTA_CHECKING) {
        ota_unlock();
        return;
    }
    ota_trigger_active = true;
    ota_unlock();

    if (xTaskCreate(ota_trigger_task, "ota_trig", 12288, NULL, 4, NULL) != pdPASS) {
        ota_lock();
        ota_trigger_active = false;
        ota_unlock();
        ESP_LOGE(TAG, "Failed to create OTA trigger task");
    }
}

void home_ota_auto_tick(void)
{
    if (!jazztrix_auto_update())
        return;

    int64_t now = (int64_t)time(NULL);
    if (now < OTA_MIN_VALID_EPOCH)
        return;

    static int64_t next_retry_us;
    int64_t mono = esp_timer_get_time();
    if (next_retry_us && mono < next_retry_us)
        return;

    home_lock();
    bool ready = home_runtime.online && !home_runtime.setup && !home_runtime.maintenance &&
                 home_runtime.time_valid;
    home_unlock();
    if (!ready)
        return;

    ota_lock();
    bool due = phase != OTA_UPDATING && phase != OTA_CHECKING && !ota_trigger_active &&
               (last_check_epoch == 0 || now - last_check_epoch >= OTA_CHECK_INTERVAL_S);
    ota_unlock();
    if (!due)
        return;

    bool avail = false;
    esp_err_t err = home_ota_check(&avail, NULL, 0, NULL, 0);
    if (err == ESP_OK) {
        next_retry_us = 0;
        if (avail)
            home_ota_start(true);
    } else {
        next_retry_us = esp_timer_get_time() + INT64_C(3600000000);
    }
}

cJSON *home_ota_status_json(void)
{
    char latest[OTA_VER_MAX];
    char url[OTA_URL_MAX];
    char err[OTA_ERR_MAX];
    bool avail;
    ota_phase_t p;
    int64_t checked;

    ota_lock();
    snprintf(latest, sizeof latest, "%s", cached_latest);
    snprintf(url, sizeof url, "%s", cached_url);
    snprintf(err, sizeof err, "%s", last_error);
    avail = cached_available;
    p = phase;
    checked = last_check_epoch;
    ota_unlock();

    cJSON *j = cJSON_CreateObject();
    if (!j)
        return NULL;
    const char *running = esp_app_get_description()->version;
    bool ok = cJSON_AddStringToObject(j, "running", running) &&
              cJSON_AddBoolToObject(j, "available", avail) &&
              cJSON_AddStringToObject(j, "latest", latest) &&
              cJSON_AddStringToObject(j, "asset_url", url) &&
              cJSON_AddStringToObject(j, "state", phase_name(p)) &&
              cJSON_AddStringToObject(j, "message", err) &&
              cJSON_AddBoolToObject(j, "auto_update", jazztrix_auto_update()) &&
              cJSON_AddNumberToObject(j, "last_check", (double)checked);
    if (!ok) {
        cJSON_Delete(j);
        return NULL;
    }
    return j;
}
