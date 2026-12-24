#include "wifi_station.h"
#include "buzzer.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "wifi";
static const char *NVS_NAMESPACE = "wifi_cfg";
static const char *NVS_KEY_SSID = "ssid";
static const char *NVS_KEY_PASS = "pass";

static bool s_connected = false;
static bool s_started = false;
static bool s_reconfiguring = false;
static bool s_has_credentials = false;
static char s_ssid[33] = {0};
static char s_password[65] = {0};
static char s_status[64] = "not_configured";
static wifi_status_callback_t s_status_callback = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static int s_reconnect_attempt = 0;

static void cancel_reconnect_timer(void)
{
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_started && s_has_credentials && !s_connected && !s_reconfiguring) {
        esp_wifi_connect();
    }
}

static void schedule_reconnect(void)
{
    static const int64_t backoff_ms[] = {1000, 2000, 5000};
    int idx = s_reconnect_attempt < 3 ? s_reconnect_attempt : 2;
    int64_t delay_ms = backoff_ms[idx];
    if (s_reconnect_attempt < 3) {
        s_reconnect_attempt++;
    }
    if (!s_reconnect_timer) {
        const esp_timer_create_args_t args = {
            .callback = &reconnect_timer_cb,
            .name = "wifi_reconnect",
        };
        if (esp_timer_create(&args, &s_reconnect_timer) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create reconnect timer");
            return;
        }
    }
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, delay_ms * 1000LL);
}

static const char *disconnect_reason_to_status(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "wifi_ap_not_found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AKMP_INVALID:
        return "wifi_auth_failed";
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_ASSOC_EXPIRE:
    case WIFI_REASON_ASSOC_FAIL:
        return "wifi_auth_timeout";
    default:
        return "disconnected";
    }
}

static void set_status(const char *status)
{
    if (strncmp(s_status, status, sizeof(s_status)) == 0) {
        return;
    }
    strncpy(s_status, status, sizeof(s_status) - 1);
    s_status[sizeof(s_status) - 1] = '\0';
    if (s_status_callback) {
        s_status_callback(s_status);
    }
}

static esp_err_t load_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        s_has_credentials = false;
        set_status("not_configured");
        return err;
    }

    size_t ssid_len = sizeof(s_ssid);
    size_t pass_len = sizeof(s_password);
    err = nvs_get_str(nvs, NVS_KEY_SSID, s_ssid, &ssid_len);
    if (err == ESP_OK) {
        esp_err_t pass_err = nvs_get_str(nvs, NVS_KEY_PASS, s_password, &pass_len);
        if (pass_err != ESP_OK) {
            s_password[0] = '\0';
        }
    }
    nvs_close(nvs);

    s_has_credentials = (err == ESP_OK && s_ssid[0] != '\0');
    set_status(s_has_credentials ? "loaded" : "not_configured");
    return err;
}

static esp_err_t save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, NVS_KEY_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t apply_credentials(void)
{
    if (!s_has_credentials) {
        ESP_LOGW(TAG, "WiFi credentials are not configured");
        set_status("not_configured");
        return ESP_ERR_INVALID_STATE;
    }

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, s_ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, s_password, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.pmf_cfg.capable = false;
    wifi_config.sta.pmf_cfg.required = false;

    cancel_reconnect_timer();
    s_reconnect_attempt = 0;

    bool restart_wifi = s_started;
    if (restart_wifi) {
        s_reconfiguring = true;
        s_connected = false;
        ESP_LOGI(TAG, "Stopping current WiFi connection before applying new credentials");
        esp_err_t stop_err = esp_wifi_stop();
        if (stop_err != ESP_OK) {
            s_reconfiguring = false;
            set_status("stop_failed");
            return stop_err;
        }
        s_started = false;
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        s_reconfiguring = false;
        set_status("config_failed");
        return err;
    }

    if (restart_wifi) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            s_reconfiguring = false;
            set_status("start_failed");
            return err;
        }
    }
    set_status("connecting");
    ESP_LOGI(TAG, "Connecting to %s...", s_ssid);
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                                int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        s_started = true;
        s_reconfiguring = false;
        s_reconnect_attempt = 0;
        if (s_has_credentials) {
            esp_wifi_connect();
            set_status("connecting");
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_STOP) {
        cancel_reconnect_timer();
        s_started = false;
        s_connected = false;
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_reconfiguring) {
            ESP_LOGI(TAG, "WiFi disconnected for credential update");
            return;
        }
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0;
        bool was_connected = s_connected;
        s_connected = false;
        ESP_LOGW(TAG, "WiFi disconnected (reason=%u)%s", reason,
                 s_has_credentials ? ", scheduling reconnect..." : "");
        const char *next_status = "not_configured";
        if (s_has_credentials) {
            next_status = was_connected ? "disconnected" : disconnect_reason_to_status(reason);
        }
        set_status(next_status);
        if (s_has_credentials) {
            schedule_reconnect();
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        cancel_reconnect_timer();
        s_reconnect_attempt = 0;
        ESP_LOGI(TAG, "WiFi connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        bool newly_connected = !s_connected;
        s_connected = true;
        if (newly_connected) {
            buzzer_play_async(BUZZER_MELODY_WIFI_CONNECTED);
        }
        char status[64];
        snprintf(status, sizeof(status), "connected:" IPSTR, IP2STR(&event->ip_info.ip));
        set_status(status);
    }
}

esp_err_t wifi_init(void)
{
    load_credentials();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                         &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                         &wifi_event_handler, NULL, &instance_got_ip));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (s_has_credentials) {
        ESP_ERROR_CHECK(apply_credentials());
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    return ESP_OK;
}

esp_err_t wifi_start(void)
{
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }
    if (!s_has_credentials) {
        ESP_LOGW(TAG, "WiFi credentials missing; use BLE provisioning");
    }
    return ESP_OK;
}

void wifi_disconnect(void)
{
    s_reconfiguring = true;
    cancel_reconnect_timer();
    if (s_started) {
        esp_wifi_disconnect();
    }
}

esp_err_t wifi_set_credentials(const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0' || strlen(ssid) > 32 || (password && strlen(password) > 64)) {
        set_status("invalid_credentials");
        return ESP_ERR_INVALID_ARG;
    }

    strncpy(s_ssid, ssid, sizeof(s_ssid) - 1);
    s_ssid[sizeof(s_ssid) - 1] = '\0';
    strncpy(s_password, password ? password : "", sizeof(s_password) - 1);
    s_password[sizeof(s_password) - 1] = '\0';
    s_has_credentials = true;

    esp_err_t err = save_credentials(s_ssid, s_password);
    if (err != ESP_OK) {
        set_status("save_failed");
        return err;
    }
    return apply_credentials();
}

bool wifi_is_connected(void)
{
    return s_connected;
}

bool wifi_has_credentials(void)
{
    return s_has_credentials;
}

const char *wifi_get_status_text(void)
{
    return s_status;
}

void wifi_set_status_callback(wifi_status_callback_t callback)
{
    s_status_callback = callback;
}
