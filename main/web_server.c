#include "web_server.h"
#include "ble_service.h"
#include "camera_driver.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "web";

#define SHOT_QUEUE_CAPACITY 8
#define RELOAD_QUEUE_CAPACITY 8
#define EVENTS_JSON_CAPACITY 2048
#define VIDEO_HEADER_LEN 21
#define VIDEO_TASK_STACK_SIZE 4096
#define VIDEO_TASK_DELAY_MS 5

static httpd_handle_t s_server = NULL;
static SemaphoreHandle_t s_shot_mutex = NULL;
static SemaphoreHandle_t s_video_mutex = NULL;
static TaskHandle_t s_video_task = NULL;
static int s_video_fd = -1;
static uint32_t s_next_video_frame_id = 1;
static uint32_t s_last_sent_video_frame_id = 0;

typedef struct {
    uint32_t id;
    uint8_t *jpeg;
    int jpeg_len;
    int width;
    int height;
} shot_entry_t;

typedef struct {
    uint32_t id;
    uint32_t timestamp_ms;
    uint8_t *jpeg;
    int jpeg_len;
    int width;
    int height;
} video_frame_t;

// Shared shot data protected by mutex
static shot_entry_t s_shots[SHOT_QUEUE_CAPACITY];
static int s_shot_start = 0;
static int s_shot_count = 0;
static uint32_t s_next_shot_id = 1;
static uint32_t s_reload_ids[RELOAD_QUEUE_CAPACITY];
static int s_reload_start = 0;
static int s_reload_count = 0;
static uint32_t s_next_reload_id = 1;
static video_frame_t s_video_frame;
static char s_events_json[EVENTS_JSON_CAPACITY];

// HTML page
static const char HTML_PAGE[] =
"<!DOCTYPE html><html><head>"
"<title>DeadEyeShot</title>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<style>"
"body{font-family:sans-serif;text-align:center;background:#1a1a2e;color:#eee}"
"h1{color:#e94560}"
".s{font-size:2em;color:#0f3460;background:#e94560;padding:10px 20px;"
"border-radius:8px;display:inline-block;font-weight:bold}"
".w{position:relative;display:inline-block;border:2px solid #e94560;"
"border-radius:8px;margin:10px}"
".w img{display:block;border-radius:6px}"
".lb{color:#aaa;font-size:0.8em;margin-top:4px}"
"</style></head><body>"
"<h1>DeadEyeShot</h1>"
"<div id='sc' class='s'>WAITING</div>"
"<br>"
"<div class='w' id='wrap' style='display:none'>"
"<img id='pic' src='' width='320' height='240'>"
"</div>"
"<p id='info'></p>"
"<script>"
"function u(){"
"var r=new XMLHttpRequest();"
"r.onload=function(){"
"var d=JSON.parse(r.responseText);"
"if(d.has_shot){"
"document.getElementById('sc').textContent='CAPTURED';"
"document.getElementById('pic').src='/shot/'+d.id+'.jpg?t='+Date.now();"
"document.getElementById('wrap').style.display='inline-block';"
"document.getElementById('info').textContent="
"'#'+d.id+' '+d.w+'x'+d.h+' '+d.jpeg_len+' bytes';"
"}else{document.getElementById('sc').textContent='WAITING';}"
"}};"
"r.open('GET','/api/shot');r.send();"
"}"
"setInterval(u,2000);u();"
"</script></body></html>";

static void set_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, PUT, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, Access-Control-Request-Private-Network");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Private-Network", "true");
}

static void free_shot_entry(shot_entry_t *entry)
{
    if (entry->jpeg) {
        free(entry->jpeg);
    }
    memset(entry, 0, sizeof(*entry));
}

static void put_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xff);
    dst[1] = (uint8_t)((value >> 8) & 0xff);
}

static void put_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xff);
    dst[1] = (uint8_t)((value >> 8) & 0xff);
    dst[2] = (uint8_t)((value >> 16) & 0xff);
    dst[3] = (uint8_t)((value >> 24) & 0xff);
}

static shot_entry_t *get_latest_shot(void)
{
    if (s_shot_count <= 0) {
        return NULL;
    }
    int index = (s_shot_start + s_shot_count - 1) % SHOT_QUEUE_CAPACITY;
    return &s_shots[index];
}

static shot_entry_t *find_shot_by_id(uint32_t id)
{
    for (int i = 0; i < s_shot_count; i++) {
        int index = (s_shot_start + i) % SHOT_QUEUE_CAPACITY;
        if (s_shots[index].id == id) {
            return &s_shots[index];
        }
    }
    return NULL;
}

static uint32_t get_oldest_id(void)
{
    if (s_shot_count <= 0) {
        return 0;
    }
    return s_shots[s_shot_start].id;
}

static uint32_t get_latest_id(void)
{
    shot_entry_t *latest = get_latest_shot();
    return latest ? latest->id : 0;
}

static void close_video_client(void)
{
    if (s_server && s_video_fd >= 0) {
        ESP_LOGI(TAG, "Closing video websocket fd=%d", s_video_fd);
        httpd_sess_trigger_close(s_server, s_video_fd);
    }
    s_video_fd = -1;
    s_last_sent_video_frame_id = 0;
}

static bool copy_video_frame(video_frame_t *copy)
{
    bool ok = false;
    memset(copy, 0, sizeof(*copy));

    xSemaphoreTake(s_video_mutex, portMAX_DELAY);
    if (s_video_frame.jpeg && s_video_frame.jpeg_len > 0) {
        copy->jpeg = (uint8_t *)malloc(s_video_frame.jpeg_len);
        if (copy->jpeg) {
            memcpy(copy->jpeg, s_video_frame.jpeg, s_video_frame.jpeg_len);
            copy->id = s_video_frame.id;
            copy->timestamp_ms = s_video_frame.timestamp_ms;
            copy->jpeg_len = s_video_frame.jpeg_len;
            copy->width = s_video_frame.width;
            copy->height = s_video_frame.height;
            ok = true;
        }
    }
    xSemaphoreGive(s_video_mutex);

    return ok;
}

static void video_task(void *arg)
{
    uint32_t sent_count = 0;
    int64_t log_start = esp_timer_get_time();

    while (1) {
        if (!s_server || s_video_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        video_frame_t frame;
        if (!copy_video_frame(&frame)) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (frame.id == s_last_sent_video_frame_id) {
            free(frame.jpeg);
            vTaskDelay(pdMS_TO_TICKS(VIDEO_TASK_DELAY_MS));
            continue;
        }

        size_t packet_len = VIDEO_HEADER_LEN + frame.jpeg_len;
        uint8_t *packet = (uint8_t *)malloc(packet_len);
        if (!packet) {
            ESP_LOGE(TAG, "Failed to allocate video packet (%u bytes)", (unsigned)packet_len);
            free(frame.jpeg);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        packet[0] = 'D';
        packet[1] = 'E';
        packet[2] = 'S';
        packet[3] = '1';
        packet[4] = 1;
        put_u32_le(packet + 5, frame.id);
        put_u16_le(packet + 9, (uint16_t)frame.width);
        put_u16_le(packet + 11, (uint16_t)frame.height);
        put_u32_le(packet + 13, (uint32_t)frame.jpeg_len);
        put_u32_le(packet + 17, frame.timestamp_ms);
        memcpy(packet + VIDEO_HEADER_LEN, frame.jpeg, frame.jpeg_len);

        httpd_ws_frame_t ws_frame;
        memset(&ws_frame, 0, sizeof(ws_frame));
        ws_frame.type = HTTPD_WS_TYPE_BINARY;
        ws_frame.payload = packet;
        ws_frame.len = packet_len;

        esp_err_t err = httpd_ws_send_frame_async(s_server, s_video_fd, &ws_frame);
        free(packet);
        free(frame.jpeg);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Video websocket send failed: 0x%x", err);
            close_video_client();
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        s_last_sent_video_frame_id = frame.id;
        sent_count++;
        int64_t now = esp_timer_get_time();
        if (now - log_start >= 5000000) {
            float fps = sent_count * 1000000.0f / (now - log_start);
            ESP_LOGI(TAG, "Video websocket %.1f fps", fps);
            sent_count = 0;
            log_start = now;
        }
    }
}

static esp_err_t root_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, HTML_PAGE, strlen(HTML_PAGE));
    return ESP_OK;
}

static esp_err_t options_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t video_ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        int fd = httpd_req_to_sockfd(req);
        if (s_video_fd >= 0 && s_video_fd != fd) {
            close_video_client();
        }
        s_video_fd = fd;
        s_last_sent_video_frame_id = 0;
        ESP_LOGI(TAG, "Video websocket connected fd=%d", fd);
        return ESP_OK;
    }

    httpd_ws_frame_t ws_pkt;
    memset(&ws_pkt, 0, sizeof(ws_pkt));
    esp_err_t err = httpd_ws_recv_frame(req, &ws_pkt, 0);
    if (err != ESP_OK || ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
        close_video_client();
    }
    return ESP_OK;
}


static esp_err_t recv_request_body(httpd_req_t *req, char *buf, size_t buf_len)
{
    size_t remaining = req->content_len;
    size_t offset = 0;
    if (buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    while (remaining > 0 && offset < buf_len - 1) {
        int read_len = httpd_req_recv(req, buf + offset, buf_len - 1 - offset);
        if (read_len <= 0) {
            return ESP_FAIL;
        }
        offset += read_len;
        remaining -= read_len;
    }
    buf[offset] = '\0';
    return remaining == 0 ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static bool json_has_active_value(const char *json, bool active)
{
    return active ? (strstr(json, "\"active\":true") || strstr(json, "\"active\": true"))
                  : (strstr(json, "\"active\":false") || strstr(json, "\"active\": false"));
}

static void json_escape_string(const char *src, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) {
        return;
    }
    size_t out = 0;
    if (src) {
        for (size_t i = 0; src[i] != '\0' && out + 1 < dst_size; i++) {
            unsigned char ch = (unsigned char)src[i];
            if (ch == '"' || ch == '\\') {
                if (out + 2 >= dst_size) {
                    break;
                }
                dst[out++] = '\\';
                dst[out++] = (char)ch;
            } else if (ch < 0x20) {
                continue;
            } else {
                dst[out++] = (char)ch;
            }
        }
    }
    dst[out] = '\0';
}

static esp_err_t api_device_info_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");

    char escaped_name[64];
    json_escape_string(ble_service_get_device_name(), escaped_name, sizeof(escaped_name));
    char json[192];
    snprintf(json, sizeof(json),
             "{\"device_type\":\"camera\",\"bt_mac\":\"%s\",\"device_name\":\"%s\"}",
             ble_service_get_bt_mac(), escaped_name);
    httpd_resp_send(req, json, strlen(json));
    return ESP_OK;
}

static esp_err_t api_camera_state_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");

    if (req->method == HTTP_PUT) {
        char body[128];
        esp_err_t err = recv_request_body(req, body, sizeof(body));
        if (err != ESP_OK) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"error\":\"bad_body\"}");
            return ESP_OK;
        }
        if (json_has_active_value(body, true)) {
            camera_request_active(true);
        } else if (json_has_active_value(body, false)) {
            camera_request_active(false);
            close_video_client();
        } else {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_sendstr(req, "{\"error\":\"missing_active\"}");
            return ESP_OK;
        }
    }

    char escaped_name[64];
    json_escape_string(ble_service_get_device_name(), escaped_name, sizeof(escaped_name));
    char json[256];
    snprintf(json, sizeof(json),
             "{\"active\":%s,\"capturing\":%s,\"device_type\":\"camera\",\"bt_mac\":\"%s\",\"device_name\":\"%s\"}",
             camera_wants_active() ? "true" : "false",
             camera_is_active() ? "true" : "false",
             ble_service_get_bt_mac(),
             escaped_name);
    httpd_resp_send(req, json, strlen(json));
    return ESP_OK;
}

static esp_err_t shot_jpg_handler(httpd_req_t *req)
{
    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);
    shot_entry_t *shot = get_latest_shot();
    if (!shot || !shot->jpeg) {
        xSemaphoreGive(s_shot_mutex);
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    set_cors_headers(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    esp_err_t err = httpd_resp_send(req, (const char *)shot->jpeg, shot->jpeg_len);
    xSemaphoreGive(s_shot_mutex);
    return err;
}

static esp_err_t shot_id_jpg_handler(httpd_req_t *req)
{
    unsigned long parsed_id = 0;
    if (sscanf(req->uri, "/shot/%lu.jpg", &parsed_id) != 1 || parsed_id == 0) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    uint32_t id = (uint32_t)parsed_id;

    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);
    shot_entry_t *shot = find_shot_by_id(id);
    if (!shot || !shot->jpeg) {
        xSemaphoreGive(s_shot_mutex);
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    set_cors_headers(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    esp_err_t err = httpd_resp_send(req, (const char *)shot->jpeg, shot->jpeg_len);
    xSemaphoreGive(s_shot_mutex);
    return err;
}

static esp_err_t api_shot_handler(httpd_req_t *req)
{
    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);
    char json[256];
    shot_entry_t *shot = get_latest_shot();
    if (shot) {
        snprintf(json, sizeof(json),
                 "{\"has_shot\":true,\"id\":%lu,\"latest_id\":%lu,\"w\":%d,\"h\":%d,\"jpeg_len\":%d}",
                 (unsigned long)shot->id, (unsigned long)shot->id,
                 shot->width, shot->height, shot->jpeg_len);
    } else {
        snprintf(json, sizeof(json), "{\"has_shot\":false,\"latest_id\":0}");
    }
    xSemaphoreGive(s_shot_mutex);

    httpd_resp_set_type(req, "application/json");
    set_cors_headers(req);
    httpd_resp_send(req, json, strlen(json));
    return ESP_OK;
}

static uint32_t parse_query_id(httpd_req_t *req, const char *key)
{
    char query[64];
    char value[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return 0;
    }
    if (httpd_query_key_value(query, key, value, sizeof(value)) != ESP_OK) {
        return 0;
    }
    return (uint32_t)strtoul(value, NULL, 10);
}

static esp_err_t api_shot_events_handler(httpd_req_t *req)
{
    uint32_t after = parse_query_id(req, "after");
    uint32_t reload_after = parse_query_id(req, "reload_after");
    char *json = s_events_json;
    int offset = 0;

    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);

    uint32_t oldest_id = get_oldest_id();
    uint32_t latest_id = get_latest_id();
    bool overflow = (s_shot_count > 0 && after + 1 < oldest_id);

    offset += snprintf(json + offset, EVENTS_JSON_CAPACITY - offset,
                       "{\"latest_id\":%lu,\"oldest_id\":%lu,\"events\":[",
                       (unsigned long)latest_id, (unsigned long)oldest_id);

    bool first = true;
    for (int i = 0; i < s_shot_count; i++) {
        int index = (s_shot_start + i) % SHOT_QUEUE_CAPACITY;
        shot_entry_t *shot = &s_shots[index];
        if (shot->id <= after) {
            continue;
        }
        offset += snprintf(json + offset, EVENTS_JSON_CAPACITY - offset,
                           "%s{\"id\":%lu,\"w\":%d,\"h\":%d,\"jpeg_len\":%d}",
                           first ? "" : ",",
                           (unsigned long)shot->id, shot->width,
                           shot->height, shot->jpeg_len);
        first = false;
        if (offset >= EVENTS_JSON_CAPACITY - 128) {
            break;
        }
    }

    uint32_t reload_oldest_id = s_reload_count > 0 ? s_reload_ids[s_reload_start] : 0;
    uint32_t reload_latest_id = s_reload_count > 0
        ? s_reload_ids[(s_reload_start + s_reload_count - 1) % RELOAD_QUEUE_CAPACITY]
        : 0;
    bool reload_overflow = s_reload_count > 0 && reload_after + 1 < reload_oldest_id;
    offset += snprintf(json + offset, EVENTS_JSON_CAPACITY - offset,
                       "],\"overflow\":%s,\"reload_latest_id\":%lu,"
                       "\"reload_oldest_id\":%lu,\"reload_events\":[",
                       overflow ? "true" : "false",
                       (unsigned long)reload_latest_id,
                       (unsigned long)reload_oldest_id);

    first = true;
    for (int i = 0; i < s_reload_count; i++) {
        uint32_t id = s_reload_ids[(s_reload_start + i) % RELOAD_QUEUE_CAPACITY];
        if (id <= reload_after) {
            continue;
        }
        offset += snprintf(json + offset, EVENTS_JSON_CAPACITY - offset,
                           "%s{\"id\":%lu}", first ? "" : ",",
                           (unsigned long)id);
        first = false;
    }

    snprintf(json + offset, EVENTS_JSON_CAPACITY - offset,
             "],\"reload_overflow\":%s}", reload_overflow ? "true" : "false");

    xSemaphoreGive(s_shot_mutex);

    httpd_resp_set_type(req, "application/json");
    set_cors_headers(req);
    httpd_resp_send(req, json, strlen(json));
    return ESP_OK;
}

esp_err_t web_server_init(void)
{
    s_shot_mutex = xSemaphoreCreateMutex();
    s_video_mutex = xSemaphoreCreateMutex();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = WEB_SERVER_PORT;
    config.max_uri_handlers = 10;
    config.max_open_sockets = 7;
    config.uri_match_fn = httpd_uri_match_wildcard;

    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start web server");
        return ESP_FAIL;
    }

    httpd_uri_t root_uri = { .uri = "/", .method = HTTP_GET, .handler = root_handler };
    httpd_uri_t jpg_uri  = { .uri = "/shot.jpg", .method = HTTP_GET, .handler = shot_jpg_handler };
    httpd_uri_t id_jpg_uri  = { .uri = "/shot/*", .method = HTTP_GET, .handler = shot_id_jpg_handler };
    httpd_uri_t video_uri = { .uri = "/ws/video", .method = HTTP_GET, .handler = video_ws_handler, .is_websocket = true };
    httpd_uri_t events_uri  = { .uri = "/api/shot/events", .method = HTTP_GET, .handler = api_shot_events_handler };
    httpd_uri_t api_uri  = { .uri = "/api/shot", .method = HTTP_GET, .handler = api_shot_handler };
    httpd_uri_t camera_state_get_uri = { .uri = "/api/camera/state", .method = HTTP_GET, .handler = api_camera_state_handler };
    httpd_uri_t camera_state_put_uri = { .uri = "/api/camera/state", .method = HTTP_PUT, .handler = api_camera_state_handler };
    httpd_uri_t device_info_uri = { .uri = "/api/device/info", .method = HTTP_GET, .handler = api_device_info_handler };
    httpd_uri_t options_uri = { .uri = "/*", .method = HTTP_OPTIONS, .handler = options_handler };

    httpd_register_uri_handler(s_server, &options_uri);
    httpd_register_uri_handler(s_server, &root_uri);
    httpd_register_uri_handler(s_server, &jpg_uri);
    httpd_register_uri_handler(s_server, &id_jpg_uri);
    httpd_register_uri_handler(s_server, &video_uri);
    httpd_register_uri_handler(s_server, &events_uri);
    httpd_register_uri_handler(s_server, &api_uri);
    httpd_register_uri_handler(s_server, &camera_state_get_uri);
    httpd_register_uri_handler(s_server, &camera_state_put_uri);
    httpd_register_uri_handler(s_server, &device_info_uri);

    xTaskCreatePinnedToCore(video_task, "video_ws", VIDEO_TASK_STACK_SIZE,
                            NULL, 3, &s_video_task, 1);

    ESP_LOGI(TAG, "Web server started on port %d", WEB_SERVER_PORT);
    return ESP_OK;
}

void web_server_update_shot(const uint8_t *jpeg_data, int jpeg_len,
                            int width, int height)
{
    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);

    if (jpeg_data && jpeg_len > 0) {
        if (s_shot_count == SHOT_QUEUE_CAPACITY) {
            free_shot_entry(&s_shots[s_shot_start]);
            s_shot_start = (s_shot_start + 1) % SHOT_QUEUE_CAPACITY;
            s_shot_count--;
        }

        int index = (s_shot_start + s_shot_count) % SHOT_QUEUE_CAPACITY;
        shot_entry_t *shot = &s_shots[index];
        memset(shot, 0, sizeof(*shot));
        shot->jpeg = (uint8_t *)malloc(jpeg_len);
        if (shot->jpeg) {
            memcpy(shot->jpeg, jpeg_data, jpeg_len);
            shot->id = s_next_shot_id++;
            shot->jpeg_len = jpeg_len;
            shot->width = width;
            shot->height = height;
            s_shot_count++;
            ESP_LOGI(TAG, "Queued shot #%lu (%d/%d)",
                     (unsigned long)shot->id, s_shot_count, SHOT_QUEUE_CAPACITY);
        } else {
            ESP_LOGE(TAG, "Failed to allocate queued JPEG (%d bytes)", jpeg_len);
        }
    } else {
        for (int i = 0; i < SHOT_QUEUE_CAPACITY; i++) {
            free_shot_entry(&s_shots[i]);
        }
        s_shot_start = 0;
        s_shot_count = 0;
    }

    xSemaphoreGive(s_shot_mutex);
}

void web_server_update_reload(void)
{
    xSemaphoreTake(s_shot_mutex, portMAX_DELAY);

    if (s_reload_count == RELOAD_QUEUE_CAPACITY) {
        s_reload_start = (s_reload_start + 1) % RELOAD_QUEUE_CAPACITY;
        s_reload_count--;
    }
    int index = (s_reload_start + s_reload_count) % RELOAD_QUEUE_CAPACITY;
    s_reload_ids[index] = s_next_reload_id++;
    s_reload_count++;

    ESP_LOGI(TAG, "Queued reload #%lu", (unsigned long)s_reload_ids[index]);
    xSemaphoreGive(s_shot_mutex);
}

void web_server_update_video_frame(const uint8_t *jpeg_data, int jpeg_len,
                                   int width, int height)
{
    if (!jpeg_data || jpeg_len <= 0 || !s_video_mutex) {
        return;
    }

    uint8_t *copy = (uint8_t *)malloc(jpeg_len);
    if (!copy) {
        ESP_LOGW(TAG, "Failed to allocate video frame (%d bytes)", jpeg_len);
        return;
    }
    memcpy(copy, jpeg_data, jpeg_len);

    xSemaphoreTake(s_video_mutex, portMAX_DELAY);
    if (s_video_frame.jpeg) {
        free(s_video_frame.jpeg);
    }
    s_video_frame.jpeg = copy;
    s_video_frame.jpeg_len = jpeg_len;
    s_video_frame.width = width;
    s_video_frame.height = height;
    s_video_frame.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_video_frame.id = s_next_video_frame_id++;
    xSemaphoreGive(s_video_mutex);
}
