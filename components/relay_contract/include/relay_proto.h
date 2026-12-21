/**
 * @file    relay_proto.h
 * @brief   core 归一化层：唯一理解统一 JSON 协议的地方。
 *
 * 职责：校验 cmd → 调用 relay_driver → 生成 ack/state/error/hello JSON → 按 reply_route 回投。
 * 本层 **不 include 任何 mqtt / websocket / httpd 头文件**，发送能力通过
 * proto_register_sender() / proto_register_broadcast() 由适配器反向注入。
 *
 * @section flow 数据流
 * @code
 *   MQTT/WS  ──proto_submit()──────┐
 *                                  ├─> 命令队列 ─> relay 任务 ─> relay_driver
 *   HTTP     ──proto_submit_sync()─┘                    │
 *                                                      ├─> 按路由回投 ack/state
 *                                                      └─> broadcast 主动上报
 * @endcode
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 读取 WiFi STA MAC 生成设备 id、创建命令队列与 relay 任务。
 * @note  必须在三个适配器启动之前调用（适配器会注册发送回调）。
 */
esp_err_t proto_core_init(void);
/** @brief 将 GPIO 热更新放入 relay 命令队列。 */
esp_err_t proto_request_relay_reconfigure(void);

/** @brief 适配器注册"按路由发送"回调（src 同时作为注册表下标 1..3）。 */
esp_err_t proto_register_sender(proto_src_t src, proto_send_cb cb, void *user);

/** @brief 适配器注册"广播"回调，最多 4 个（WS 客户端 / SSE 队列）。 */
esp_err_t proto_register_broadcast(proto_src_t src, proto_broadcast_cb cb);

/**
 * @brief 异步投递命令（MQTT / WS 使用），响应由回调异步发出。
 * @param env 信封；成功后 env->root 所有权转交 relay 任务
 * @return ESP_OK / ESP_ERR_NO_MEM（队列满，已就地回复 4004 并释放 root）
 */
esp_err_t proto_submit(cmd_envelope_t *env);

/**
 * @brief 同步投递命令（HTTP 使用），结果作为 POST 响应体返回。
 * @param env      信封
 * @param out_json 输出 JSON 字符串（malloc，调用方 free）
 * @return ESP_OK；执行异常也以 error JSON 形式体现在 out_json 中
 * @note  等待上限 5 秒；超时的结果容器故意不释放，因 relay 任务仍持有指针。
 */
esp_err_t proto_submit_sync(cmd_envelope_t *env, char **out_json);
cJSON *proto_text_command(const char *line, char *err, size_t errlen);
char *proto_text_response(const char *json);

/**
 * @brief 主动上报一次 state 消息（boot / change / periodic / snapshot）。
 * @param cause 触发原因字符串，"cmd" 时跳过 MQTT 侧广播以避免与应答重复
 */
esp_err_t proto_broadcast_event(proto_event_t ev, const char *cause,
                                const uint8_t *chs, int n);

/** @brief 构造全量状态 state JSON（GET 状态端点 / seq 跳号自愈）。调用方 free。 */
char *proto_build_snapshot(proto_event_t ev, const char *ref, const char *cause);

/** @brief 构造 hello 消息（能力集、通道数、固件版本）。调用方 free。 */
char *proto_build_hello(void);

/** @brief 构造统一 error JSON。调用方 free。 */
char *proto_error_json(int code, const char *ref, const char *hint);

/**
 * @brief 安排点动结束定时器；回调投递内部 off 命令，仍由 relay 任务写 GPIO。
 * @param ms 闭合保持时间（毫秒）
 */
esp_err_t proto_schedule_pulse_off(uint8_t ch, uint32_t ms);

/** @brief 设备 id（形如 relay-s3-a1b2），只读。 */
const char *proto_dev_id(void);

#ifdef __cplusplus
}
#endif
