/**
 * @file ws_adapter.c
 * @brief WebSocket v2 JSON 适配器，使用 HTTP 服务任务发送文本帧。
 */
#include "relay_system.h"
#include "adapters.h"
#include "config_store.h"
#include "relay_proto.h"
#include "sdkconfig.h"
#include "auth.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WS_MAX_PAYLOAD 4096
#define WS_TX_QUEUE_LENGTH 8
#define WS_TX_JSON_SIZE 1024

static httpd_handle_t s_server;
static uintptr_t s_session_id;
static char s_path[RELAY_PATH_LEN];
static QueueHandle_t s_tx_queue;
static portMUX_TYPE s_sessions_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    int fd;
    uintptr_t session_id;
} ws_session_t;

static ws_session_t s_sessions[RELAY_WS_MAX_CLIENTS];

typedef struct {
    uintptr_t session_id;
    size_t len;
    char json[WS_TX_JSON_SIZE];
} ws_message_t;

/** @brief 配置保持与 MQTT、TCP Client 互斥。 */
static bool ws_enabled(void)
{
    const system_cfg_t *cfg = config_get();
    return cfg->ws.enabled && cfg->ws.mode == WS_MODE_SERVER &&
           !cfg->mqtt.enabled && !cfg->tcp.enabled;
}

/** @brief 握手使用与 HTTP 指令端点相同的令牌要求。 */
static esp_err_t ws_pre_handshake(httpd_req_t *req)
{
    if (!ws_enabled()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "WebSocket transport is disabled");
        return ESP_ERR_INVALID_STATE;
    }
    if (!config_get()->http.require_token) return ESP_OK;

    char cookie[160];
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) == ESP_OK) {
        char *save = NULL;
        for (char *part = strtok_r(cookie, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
            while (*part == ' ') part++;
            if (strncmp(part, "SID=", 4) == 0 && auth_check_token(part + 4)) return ESP_OK;
        }
    }
    httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    return ESP_ERR_INVALID_STATE;
}

/** @brief 记录握手后的会话，供固定内存发送队列查找。 */
static void add_session(int fd, uintptr_t session_id)
{
    portENTER_CRITICAL(&s_sessions_lock);
    int free_slot = -1;
    for (int i = 0; i < RELAY_WS_MAX_CLIENTS; i++) {
        if (s_sessions[i].fd == fd || s_sessions[i].fd == 0) {
            free_slot = i;
            if (s_sessions[i].fd == fd) break;
        }
    }
    if (free_slot >= 0) s_sessions[free_slot] = (ws_session_t){fd, session_id};
    portEXIT_CRITICAL(&s_sessions_lock);
}

/** @brief 从固定队列发送帧，命令执行任务不分配逐帧堆内存。 */
static void ws_tx_task(void *arg)
{
    ws_message_t msg;
    while (xQueueReceive(s_tx_queue, &msg, portMAX_DELAY) == pdTRUE) {
        if (!ws_enabled()) continue;
        httpd_ws_frame_t frame = {
            .type = HTTPD_WS_TYPE_TEXT,
            .final = true,
            .payload = (uint8_t *)msg.json,
            .len = msg.len,
        };
        for (int i = 0; i < RELAY_WS_MAX_CLIENTS; i++) {
            int fd = 0;
            portENTER_CRITICAL(&s_sessions_lock);
            if (s_sessions[i].fd && (!msg.session_id || s_sessions[i].session_id == msg.session_id))
                fd = s_sessions[i].fd;
            portEXIT_CRITICAL(&s_sessions_lock);
            if (!fd) continue;
            if (httpd_ws_send_data(s_server, fd, &frame) != ESP_OK) {
                portENTER_CRITICAL(&s_sessions_lock);
                if (s_sessions[i].fd == fd) s_sessions[i] = (ws_session_t){0};
                portEXIT_CRITICAL(&s_sessions_lock);
            }
        }
    }
}

/** @brief 将 JSON 复制进有界队列，避免逐次点击分配发送缓冲。 */
static void queue_frame(uintptr_t session_id, const char *json, size_t len)
{
    if (!s_tx_queue || !json || len >= WS_TX_JSON_SIZE) return;
    ws_message_t msg = {.session_id = session_id, .len = len};
    memcpy(msg.json, json, len);
    msg.json[len] = '\0';
    xQueueSend(s_tx_queue, &msg, 0);
}

/** @brief 会话上下文保存整数标识，无需释放内存。 */
static void release_session(void *ctx)
{
    (void)ctx;
}

/** @brief 握手后发送 hello，随后接收完整的 UTF-8 JSON 文本帧。 */
static esp_err_t ws_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    if (!ws_enabled()) return ESP_ERR_INVALID_STATE;
    if (req->method == HTTP_GET) {
        if (httpd_ws_get_fd_info(s_server, fd) != HTTPD_WS_CLIENT_WEBSOCKET)
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "WebSocket upgrade required");
        int fds[CONFIG_LWIP_MAX_SOCKETS];
        size_t count = sizeof(fds) / sizeof(fds[0]);
        unsigned clients = 0;
        if (httpd_get_client_list(s_server, &count, fds) != ESP_OK) return ESP_FAIL;
        for (size_t i = 0; i < count; i++) {
            if (fds[i] != fd && httpd_ws_get_fd_info(s_server, fds[i]) == HTTPD_WS_CLIENT_WEBSOCKET)
                clients++;
        }
        if (clients >= RELAY_WS_MAX_CLIENTS) return ESP_ERR_NO_MEM;
        if (++s_session_id == 0) s_session_id++;
        req->sess_ctx = (void *)s_session_id;
        req->free_ctx = release_session;
        add_session(fd, s_session_id);
        char *hello = proto_build_hello();
        if (!hello) return ESP_ERR_NO_MEM;
        queue_frame(s_session_id, hello, strlen(hello));
        free(hello);
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {0};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK) return err;
    if (frame.len > WS_MAX_PAYLOAD) return ESP_ERR_INVALID_SIZE;
    uint8_t *buf = calloc(1, frame.len + 1);
    if (!buf) return ESP_ERR_NO_MEM;
    frame.payload = buf;
    if (frame.len) err = httpd_ws_recv_frame(req, &frame, frame.len);
    cJSON *root = NULL;
    if (err == ESP_OK && frame.type == HTTPD_WS_TYPE_TEXT && frame.final &&
        !memchr(buf, 0, frame.len)) {
        root = cJSON_ParseWithLengthOpts((const char *)buf, frame.len + 1, NULL, true);
    }
    free(buf);
    if (err != ESP_OK) return err;
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        char *error = proto_error_json(1001, NULL, "expected a JSON object in a text frame");
        if (!error) return ESP_ERR_NO_MEM;
        queue_frame((uintptr_t)req->sess_ctx, error, strlen(error));
        free(error);
        return ESP_OK;
    }
    cmd_envelope_t env = {0};
    env.route.src = PROTO_SRC_WS;
    env.route.reply_ctx = req->sess_ctx;
    env.root = root;
    proto_submit(&env);
    return ESP_OK;
}

/** @brief 回送发起命令的 WebSocket 会话。 */
void ws_adapter_send(const reply_route_t *route, const char *json, size_t len, void *user)
{
    if (route->reply_ctx) queue_frame((uintptr_t)route->reply_ctx, json, len);
}

/** @brief 广播到当前在线的 WebSocket 会话。 */
void ws_adapter_broadcast(const char *json)
{
    if (json) queue_frame(0, json, strlen(json));
}

/** @brief 注册配置中的路径，连接时检查当前启用状态。 */
esp_err_t ws_adapter_start(httpd_handle_t server)
{
    s_server = server;
    s_tx_queue = xQueueCreate(WS_TX_QUEUE_LENGTH, sizeof(ws_message_t));
    if (!s_tx_queue) return ESP_ERR_NO_MEM;
    if (xTaskCreate(ws_tx_task, "ws_tx", 4096, NULL, 4, NULL) != pdPASS) {
        vQueueDelete(s_tx_queue);
        s_tx_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    strlcpy(s_path, config_get()->ws.path, sizeof(s_path));
    httpd_uri_t uri = {
        .uri = s_path,
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
        .ws_pre_handshake_cb = ws_pre_handshake,
    };
    esp_err_t err = httpd_register_uri_handler(server, &uri);
    if (err != ESP_OK) return err;
    proto_register_sender(PROTO_SRC_WS, ws_adapter_send, NULL);
    proto_register_broadcast(PROTO_SRC_WS, ws_adapter_broadcast);
    return ESP_OK;
}
