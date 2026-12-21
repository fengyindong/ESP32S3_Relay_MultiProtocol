/**
 * @file    ws_adapter.c
 * @brief   adapters 层 / WebSocket 管道（mode:server，复用 httpd 内建 WS 支持）。
 *
 * 只做搬运：Text Frame → cJSON_Parse → 组装 cmd_envelope_t（带 fd 作为 reply_ctx）
 * → proto_submit；归一化层结果通过 ws_adapter_send 按 fd 回投，
 * 主动上报通过 ws_adapter_broadcast 群发。
 * @note mode:client（设备外连 WS 服务器）为预留，见 README「实现边界」。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "adapters.h"
#include "config_store.h"
#include "relay_proto.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "ws_ad";
static httpd_handle_t s_server;
/* 在线客户端 fd 表；0 表示空槽。断开时由 httpd 异步发送失败隐式淘汰 */
static int s_fds[RELAY_WS_MAX_CLIENTS];

/** @brief 把新握手的 fd 加入在线表（去重，最多 RELAY_WS_MAX_CLIENTS 个） */
static void add_fd(int fd)
{
    for (int i = 0; i < RELAY_WS_MAX_CLIENTS; i++) {
        if (s_fds[i] == fd) return;
        if (s_fds[i] == 0) { s_fds[i] = fd; return; }
    }
}

/**
 * @brief 以异步方式向单个客户端发送一条 Text Frame。
 * @note  使用 httpd_ws_send_frame_async，避免在归一化层回调里阻塞。
 */
static esp_err_t send_frame(int fd, const char *json)
{
    if (!s_server || fd <= 0) return ESP_ERR_INVALID_ARG;
    httpd_ws_frame_t pkt = {0};
    pkt.final = true;
    pkt.fragmented = false;
    pkt.type = HTTPD_WS_TYPE_TEXT;
    pkt.payload = (uint8_t *)json;
    pkt.len = strlen(json);
    return httpd_ws_send_frame_async(s_server, fd, &pkt);
}

/**
 * @brief WS 端点处理：HTTP_GET 为握手，后续调用为帧收取。
 * @note  httpd 的 WS 帧需两次 recv：第一次取长度，第二次按长度取 payload；
 *        握手成功立即推送 hello，前端据此得知通道数与能力集。
 */
static esp_err_t ws_handler(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    const system_cfg_t *cfg = config_get();
    if (!cfg->ws.enabled || cfg->mqtt.enabled || cfg->tcp.enabled) {
        if (req->method == HTTP_GET) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "WebSocket transport is disabled");
        }
        return ESP_ERR_INVALID_STATE;
    }
    const system_cfg_t *c = config_get();
    if (!c->ws.enabled || c->mqtt.enabled || c->tcp.enabled) {
        if (req->method == HTTP_GET) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "WebSocket transport is disabled");
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (req->method == HTTP_GET) {          /* GET 阶段 = WebSocket 握手完成 */
        add_fd(fd);
        char *hello = proto_build_hello();
        httpd_ws_frame_t pkt = {0};
        pkt.final = true;
        pkt.type = HTTPD_WS_TYPE_TEXT;
        pkt.payload = (uint8_t *)hello;
        pkt.len = strlen(hello);
        httpd_ws_send_frame(req, &pkt);
        free(hello);
#ifdef CONFIG_RELAY_WS_LOG_JOIN
        ESP_LOGI(TAG, "WS 客户端接入 fd=%d", fd);
#endif
        return ESP_OK;
    }

    httpd_ws_frame_t pkt = {0};
    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, 0);   /* 先取帧长度 */
    if (ret != ESP_OK) return ret;
    uint8_t *buf = NULL;
    if (pkt.len) {
        buf = calloc(1, pkt.len + 1);
        if (!buf) return ESP_ERR_NO_MEM;
        pkt.payload = buf;
        ret = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (ret != ESP_OK) { free(buf); return ret; }
    }
    if (pkt.len && buf && (pkt.type == HTTPD_WS_TYPE_TEXT || pkt.type == HTTPD_WS_TYPE_BINARY)) {
        cJSON *root = cJSON_Parse((char *)buf);
        if (root) {
            cmd_envelope_t env = {0};
            env.route.src = PROTO_SRC_WS;
            env.route.reply_ctx = (void *)(intptr_t)fd;
            env.root = root;
            if (proto_submit(&env) != ESP_OK) ESP_LOGW(TAG, "命令队列满载");
        } else {
            ESP_LOGW(TAG, "WS 收到非 JSON 帧");
        }
    }
    free(buf);
    return ret;
}

/** @brief 按归一化层透传的 reply_ctx(fd) 把应答回投给发起命令的那个客户端 */
void ws_adapter_send(const reply_route_t *route, const char *json, size_t len, void *user)
{
    (void)len;
    send_frame((int)(intptr_t)route->reply_ctx, json);
}

/** @brief 广播回调：把主动上报的 state 发给全部在线客户端 */
void ws_adapter_broadcast(const char *json)
{
    for (int i = 0; i < RELAY_WS_MAX_CLIENTS; i++)
        if (s_fds[i] > 0) send_frame(s_fds[i], json);
}

/**
 * @brief 在既有 httpd 上注册 is_websocket 端点并注册发送/广播回调。
 * @note  仅 enabled 且 mode=server 时生效；端点路径取自配置 ws.path。
 */
esp_err_t ws_adapter_start(httpd_handle_t server)
{
    const ws_cfg_t *c = &config_get()->ws;
    if (!c->enabled || c->mode == WS_MODE_CLIENT) {
        ESP_LOGI(TAG, "WS 服务端未启用（mode=%s）", c->mode == WS_MODE_CLIENT ? "client" : "disabled");
        return ESP_OK;
    }
    s_server = server;
    httpd_uri_t uri = {
        .uri = c->path,
        .method = HTTP_GET,
        .handler = ws_handler,
        .user_ctx = NULL,
        .is_websocket = true,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uri));
    proto_register_sender(PROTO_SRC_WS, ws_adapter_send, NULL);
    proto_register_broadcast(PROTO_SRC_WS, ws_adapter_broadcast);
    ESP_LOGI(TAG, "WS 端点: ws://<ip>%s", c->path);
    return ESP_OK;
}
