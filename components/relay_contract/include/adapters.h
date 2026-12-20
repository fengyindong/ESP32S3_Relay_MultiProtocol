/**
 * @file    adapters.h
 * @brief   运输管道层：MQTT / WebSocket / HTTP / TCP Client 的对外接口。
 *
 * 适配器的共同职责只有三件事：
 *  1. 从传输层取出原始 JSON 文本 → 组 cmd_envelope_t → 投递归一化层；
 *  2. 调用 proto_register_sender() 注册回投回调；
 *  3. 调用 proto_register_broadcast() 注册主动上报回调（WS/SSE）。
 * 适配器 **不做任何协议解析、不碰 GPIO、不判断业务逻辑**。
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------- HTTP 适配器 ---------------------------- */

/**
 * @brief 启动 httpd 并注册全部 URI（管理 API、命令端点、状态端点、SSE）。
 * @note  WS 服务端复用同一个 httpd 实例，需在本函数之后调用 ws_adapter_start()。
 */
esp_err_t http_adapter_start(void);

/** @brief 取得 httpd 句柄，供 WS 适配器注册 is_websocket 端点。 */
httpd_handle_t http_adapter_server_handle(void);

/** @brief 把一条上行 JSON 推入 SSE 队列；队列满时丢弃最旧消息。 */
void http_adapter_sse_push(const char *json);

/** @brief HTTP 路由回投回调（兜底空实现，HTTP 实际走 submit_sync）。 */
void http_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u);

/* -------------------------- WebSocket 适配器 -------------------------- */

/**
 * @brief 在既有 httpd 上注册 WS 端点（仅 mode=server 时生效）。
 * @param server http_adapter_server_handle() 的返回值
 */
esp_err_t ws_adapter_start(httpd_handle_t server);

/** @brief 按 reply_to 中的 fd 向单个 WS 客户端回投。 */
void ws_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u);

/** @brief 向全部在线 WS 客户端广播。 */
void ws_adapter_broadcast(const char *json);

/* ---------------------------- MQTT 适配器 ---------------------------- */

/** @brief 按配置初始化 esp-mqtt 客户端、注册事件回调并启动。 */
esp_err_t mqtt_adapter_start(void);

/** @brief 配置热更新后停止并重建 MQTT 客户端。 */
esp_err_t mqtt_adapter_restart(void);

/** @brief 发布到 route->reply_to（为空则用 state_topic）。 */
void mqtt_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u);

/* --------------------------- TCP Client 适配器 --------------------------- */

/** @brief 按配置启动 TCP Client 任务，并注册按路由发送 / 广播回调。 */
esp_err_t tcp_adapter_start(void);

/** @brief 配置热更新后让 TCP Client 立即按新配置重连。 */
esp_err_t tcp_adapter_restart(void);

/** @brief 当前 TCP 链路是否已连接（供 /api/status 与控制台展示）。 */
bool tcp_adapter_connected(void);

/** @brief 发送回调：把上行 JSON 以「一行一条」写给服务器。 */
void tcp_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u);

/** @brief 广播回调：把主动上报 state 也推送到 TCP 服务器（由配置开关控制）。 */
void tcp_adapter_broadcast(const char *json);

#ifdef __cplusplus
}
#endif
