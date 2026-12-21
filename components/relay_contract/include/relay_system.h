/**
 * @file    relay_system.h
 * @brief   全局公共契约：编译期常量、枚举、配置结构体与跨层数据类型。
 *
 * @section layering 分层约定
 * @code
 *   components/transport_*（搬运 JSON）──┐
 *                                        ├──> core/relay_proto.c ──> core/relay_driver.c
 *   HTTP 同步 / 异步入口            ─────┘       (归一化)              (执行 GPIO)
 *
 *   components/relay_contract 提供契约头；main/system 提供配置、认证、网络；
 *   components/web_console 提供内嵌页面。
 * @endcode
 *
 * 本头文件 **只放类型与常量，不放函数声明**。各模块的 API 分别声明在
 * config_store.h / auth.h / relay_driver.h / relay_proto.h /
 * net_manager.h / web_ui.h / adapters.h 中，实现文件按需 include，
 * 避免"一个巨型头文件把全部层耦合在一起"。
 *
 * @note 所有从 config_get() 返回的指针均指向进程内唯一配置快照，只读，
 *       生命周期与固件一致；禁止调用方保存后长期跨任务写入。
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"   /* httpd_req_t / httpd_handle_t（web_ui.h、adapters.h 需要） */
#include "cJSON.h"             /* cJSON*（配置补丁、命令信封需要） */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 编译期常量
 *    修改后需要全量重编译；运行时可变参数一律放 system_cfg_t（NVS）。
 * ========================================================================== */
#define RELAY_PROTO_VER        2          /**< 统一 JSON 协议版本，命令端必须匹配 */
#define RELAY_FW_VER           "V2.0"    /**< 固件版本，随 hello 消息上报 */
#define RELAY_MAX_CH           8          /**< 最大继电器通道数（决定所有定长数组） */
#define RELAY_CMD_ID_LEN       32         /**< 命令 id 缓冲区长度（含 '\\0'） */
#define RELAY_DEV_ID_LEN       32         /**< 设备 id 缓冲区长度 */
#define RELAY_TOPIC_LEN        128        /**< MQTT topic / 应答目标长度 */
#define RELAY_URI_LEN          192        /**< MQTT/WS broker URI 长度 */
#define RELAY_HOST_LEN         64         /**< TCP 服务器主机名 / IP 长度 */
#define RELAY_PATH_LEN         64         /**< HTTP 端点 / WS 路径长度 */
#define RELAY_NAME_LEN         64         /**< 用户名、密码、子协议等通用名称长度 */
#define RELAY_MAX_JSON         2048       /**< 单条 JSON 载荷上限，防止 OOM */
#define RELAY_QUEUE_LEN        16         /**< 归一化层命令队列深度 */
#define RELAY_IDEM_CACHE       64         /**< 命令幂等结果缓存条目数（环形覆盖） */
#define RELAY_WS_MAX_CLIENTS   4          /**< 同时在线的 WebSocket 客户端上限 */
#define RELAY_SESSIONS         4          /**< 并发生效的登录会话数 */
#define RELAY_TOKEN_BYTES      32         /**< session token 随机字节数（hex 后 64 字符） */
#define RELAY_SALT_BYTES       16         /**< 密码 KDF 盐长度 */
#define RELAY_HASH_BYTES       32         /**< SHA-256 摘要长度 */
#define RELAY_KDF_ROUNDS       10000      /**< 口令派生迭代轮数 */
#define RELAY_BOOT_GUARD_MS    60000      /**< 静态 IP 安全网：启动后无人登录则回退 DHCP */
#define RELAY_DEFAULT_USER     "admin"    /**< 出厂登录账号 */
#define RELAY_DEFAULT_PASS     "admin123" /**< 出厂登录密码（首次登录强制修改） */

/* ==========================================================================
 * 2. 枚举
 * ========================================================================== */

/** 命令来源，同时用作「发送回调注册表」的数组下标（1..4，0 保留） */
typedef enum {
    PROTO_SRC_MQTT = 1,
    PROTO_SRC_WS   = 2,
    PROTO_SRC_HTTP = 3,
    PROTO_SRC_TCP  = 4     /**< TCP Client：设备外连服务器，按行分帧收发文本指令 */
} proto_src_t;

/** WebSocket 工作模式：设备内嵌服务端（浏览器直连）或设备作为客户端外连 */
typedef enum { WS_MODE_SERVER = 0, WS_MODE_CLIENT = 1 } ws_mode_t;

/** STA 侧地址获取方式 */
typedef enum { IP_MODE_DHCP = 0, IP_MODE_STATIC = 1 } ip_mode_t;

/** 上行 state 消息的事件类型，写入 event 字段 */
typedef enum {
    PROTO_EV_EXEC = 0,      /**< 命令执行后的结果快照 */
    PROTO_EV_CHANGE,        /**< GPIO 状态发生变化的主动上报 */
    PROTO_EV_BOOT,          /**< 启动完成 */
    PROTO_EV_PERIODIC,      /**< 周期上报（预留） */
    PROTO_EV_SNAPSHOT       /**< 全量状态同步（GET /api/state、seq 跳号自愈） */
} proto_event_t;

/* ==========================================================================
 * 3. 跨层数据类型
 * ========================================================================== */

/**
 * @brief 应答路由：由「适配器」在投递命令时填写，归一化层只透传、不解释。
 *
 * 这是协议与传输解耦的关键——归一化层不需要知道 MQTT topic、
 * WebSocket fd 或 HTTP 请求句柄分别是什么。
 */
typedef struct {
    proto_src_t src;                        /**< 来源通道，决定调用哪个发送回调 */
    void       *reply_ctx;                  /**< MQTT:NULL / WS:(void*)fd / HTTP:NULL */
    char        reply_to[RELAY_TOPIC_LEN];  /**< 应答目标；MQTT 为 state_topic，其余留空 */
    bool         text_mode;
} reply_route_t;

/**
 * @brief 命令信封：适配器 → 归一化层的唯一投递载体（按值拷贝进队列）。
 *
 * @note  root 的所有权在 xQueueSend 成功后 **转交 relay 任务**，
 *        由其调用 cJSON_Delete；投递方不得再访问或释放。
 * @note  sync=true 时由 proto_submit_sync 使用，done_sem / out_json
 *        指向堆上的同步结果容器，避免 HTTP 等待超时后任务踩到失效栈。
 */
typedef struct {
    reply_route_t route;
    cJSON        *root;          /**< 已解析的命令 JSON 树 */
    int64_t       received_ms;   /**< 入队时刻，用于 ttl 过期判定 */
    bool          sync;          /**< true = HTTP 同步等待响应体 */
    void         *done_sem;      /**< SemaphoreHandle_t，仅 sync 模式有效 */
    char        **out_json;      /**< 同步结果（malloc，调用方 free） */
} cmd_envelope_t;

/** 归一化层 → 适配器：按路由发送一条上行 JSON */
typedef void (*proto_send_cb)(const reply_route_t *route, const char *json,
                              size_t len, void *user);

/** 归一化层 → 适配器：向所有监听者广播一条上行 JSON（WS/SSE） */
typedef void (*proto_broadcast_cb)(const char *json);

/* ==========================================================================
 * 4. 配置 schema（对应 NVS blob "relay_cfg" / "config"，cfg_ver = 3）
 *    system_cfg_t 以二进制整体存取；结构体布局变化必须同步提升 cfg_ver，
 *    否则 config_store_init() 会判定旧数据无效并回落到默认值。
 * ========================================================================== */

/** WiFi STA 凭据与主机名；ssid 为空表示尚未配网，启动时进入 SoftAP */
typedef struct {
    char ssid[33];
    char password[65];
    char hostname[32];
} wifi_cfg_t;

/** IP 配置；mode=static 时 addr/gw/mask/dns 全部要求合法 IPv4 字符串 */
typedef struct {
    ip_mode_t mode;
    char addr[16], gw[16], mask[16], dns[16];
} ip_cfg_t;

/** MQTT 适配器配置（broker / 认证 / 主题 / QoS） */
typedef struct {
    bool enabled;
    char uri[RELAY_URI_LEN];
    char user[RELAY_NAME_LEN], password[RELAY_NAME_LEN];
    char cmd_topic[RELAY_TOPIC_LEN];    /**< 订阅：接收下行命令 */
    char state_topic[RELAY_TOPIC_LEN];  /**< 发布：上行状态与应答 */
    int  qos;
    bool retain, always_broadcast;      /**< 兼容旧配置字段，传输广播由当前选定通道决定 */
} mqtt_cfg_t;

/** WebSocket 适配器配置；mode=server 时 path 为设备内嵌端点 */
typedef struct {
    bool enabled;
    ws_mode_t mode;
    char uri[RELAY_URI_LEN];            /**< client 模式的目标服务器（预留） */
    char path[RELAY_PATH_LEN];
    char subprotocol[RELAY_NAME_LEN];
} ws_cfg_t;

/**
 * @brief TCP Client 适配器配置：设备主动连接远端 TCP 服务器。
 * @note  帧格式为「一行一条 JSON + \\n」；send 回调同样追加换行。
 *        keepalive_s=0 关闭心跳，reconnect_ms 为断线后的重试间隔。
 */
typedef struct {
    bool     enabled;
    char     host[RELAY_HOST_LEN];      /**< 服务器 IP 或域名 */
    uint16_t port;                     /**< 服务器端口 */
    int      reconnect_ms;             /**< 断线重连间隔，1000..60000 */
    int      keepalive_s;              /**< 空闲心跳间隔（秒），0 关闭 */
    bool     always_broadcast;         /**< 兼容旧配置字段，传输广播由当前选定通道决定 */
    char     client_id[RELAY_NAME_LEN];/**< 上线时附带的设备标识，可留空 */
} tcp_cfg_t;

/** HTTP 适配器配置：三个可自定义端点 + 数据面是否需要登录 token */
typedef struct {
    bool enabled;
    char cmd_path[RELAY_PATH_LEN];      /**< POST 命令端点 */
    char state_path[RELAY_PATH_LEN];   /**< GET 状态快照端点 */
    char events_path[RELAY_PATH_LEN];  /**< GET SSE 事件流端点 */
    bool require_token;
} http_cfg_t;

/** 继电器驱动配置：引脚、路数、互锁、恢复策略、最小动作间隔 */
typedef struct {
    int      count;
    char     restore[16];               /**< "last" = 上电恢复上次状态，其余 = 全关 */
    int      min_interval_ms;           /**< 同一通道两次动作的最小间隔，保护继电器 */
    bool     report_change, active_low; /**< active_low=true 时物理电平与逻辑值相反 */
    uint8_t  gpios[RELAY_MAX_CH];
    uint8_t  interlock[RELAY_MAX_CH][2]; /**< 每组一对互斥通道 */
    int      interlock_groups;
} relay_cfg_t;

/** 管理面认证配置；密码 hash/salt 单独存于 NVS 命名空间 "auth_cfg" */
typedef struct { char user[RELAY_NAME_LEN]; bool must_change; int token_ttl; } auth_cfg_t;

/** 完整配置快照，全局唯一实例由 config_store.c 持有 */
typedef struct {
    int         cfg_ver;
    wifi_cfg_t  wifi;
    ip_cfg_t    ip;
    auth_cfg_t  auth;
    mqtt_cfg_t  mqtt;
    ws_cfg_t    ws;
    http_cfg_t  http;
    tcp_cfg_t   tcp;
    relay_cfg_t relay;
    int         offline_reboot_min;  /**< 断网自动重启阈值（分钟），0 = 关闭 */
} system_cfg_t;

/**
 * @brief 单通道状态点。
 * @note  physical 是实际写出的 GPIO 电平；active_low 模块下与 value 不同。
 *        0xFF 是哨兵值，表示"尚未写入物理引脚"，用于强制刷新。
 */
typedef struct { uint8_t ch; bool value; uint8_t physical; } relay_point_t;

#ifdef __cplusplus
}
#endif
