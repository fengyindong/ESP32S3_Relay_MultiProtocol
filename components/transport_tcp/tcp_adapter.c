/**
 * @file    tcp_adapter.c
 * @brief   transport_tcp 组件 / TCP Client 管道：设备主动外连远端服务器，
 *          以「一行一条 JSON + \n」的帧格式承载统一 v2 协议。
 *
 * @section flow 数据流
 * @code
 *   服务器 --(一行 JSON)--> recv --> 按 \n 切帧 --> cJSON_Parse
 *        --> cmd_envelope_t{src=PROTO_SRC_TCP} --> proto_submit()
 *   归一化层 --(ack/state/error)--> tcp_adapter_send() --> send(json + "\n")
 *   归一化层 --(主动上报)--> tcp_adapter_broadcast()（受 always_broadcast 控制）
 * @endcode
 *
 * @section thread 线程与所有权
 * 只有本组件创建的 tcp_client 任务持有 socket 的生命周期；发送回调可能来自
 * relay 任务，因此 socket 读写统一由 s_lock 保护，close 与 send 不会竞态。
 * 配置读取一律做值拷贝，避免 config_apply_patch 整体赋值时读到撕裂数据。
 *
 * @note  TLS/SSL 未实现（截图中的 SSL 勾选框在本工程里是预留项）；
 *        需要加密链路时应在 socket 之上叠加 esp-tls。
 */
#include "relay_system.h"
#include "adapters.h"
#include "config_store.h"
#include "relay_proto.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>

static const char *TAG = "tcp_ad";
static int s_sock = -1;                 /**< 当前连接套接字，-1 表示未连接 */
static bool s_connected;                /**< 连接状态（供 /api/status 展示） */
static volatile bool s_force_reconnect; /**< 配置热更新时请求立即重连 */
static TaskHandle_t s_task;             /**< TCP Client 任务句柄（只创建一次） */
static SemaphoreHandle_t s_lock;
static int64_t s_last_io_ms;            /**< 最近一次收发时间，用于空闲心跳 */

/** @brief 单调毫秒时钟（与归一化层 now_ms 同口径） */
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/**
 * @brief 关闭当前 socket 并复位连接标志。
 * @note  在锁内取出 fd 后立刻置 -1，避免 relay 任务同时向已关闭 fd 发送数据。
 */
static void close_socket(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int fd = s_sock;
    s_sock = -1;
    s_connected = false;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    xSemaphoreGive(s_lock);
}

/**
 * @brief 以「一行一条」格式写出 JSON，自动追加换行。
 * @return 实际写出的字节数；未连接或失败返回 -1。
 * @note  在锁内做 send，防止与 close_socket / 其他发送回调并发。
 */
static int write_line(const char *json)
{
    int total = -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int fd = s_sock;
    if (fd >= 0 && s_connected && json) {
        size_t len = strlen(json);
        const char *nl = "\n";
        size_t a = 0, b = 0;
        while (a < len) {
            int n = send(fd, json + a, len - a, 0);
            if (n <= 0) break;
            a += (size_t)n;
        }
        if (a == len) {
            while (b < 1) {
                int n = send(fd, nl + b, 1 - b, 0);
                if (n <= 0) break;
                b += (size_t)n;
            }
        }
        if (a == len && b == 1) total = (int)(len + 1);
    }
    xSemaphoreGive(s_lock);
    if (total > 0) s_last_io_ms = now_ms();
    else if (total < 0 && fd >= 0) close_socket();
    return total;
}

/**
 * @brief 解析一行 JSON 并投递归一化层。
 * @note  proto_submit 成功后 root 所有权转交 relay 任务，此处不得再释放。
 */
static void submit_line(char *line)
{
    if (!line || !*line) return;
    if (line[0] == ':') return;                 /* 协议内注释/心跳行，忽略 */
    cJSON *root = cJSON_Parse(line);
    if (!root) { ESP_LOGW(TAG, "收到非 JSON 行，忽略"); return; }
    cmd_envelope_t env = {0};
    env.route.src = PROTO_SRC_TCP;              /* 应答回到注册表中的 TCP 回调 */
    env.root = root;
    if (proto_submit(&env) != ESP_OK) ESP_LOGW(TAG, "命令队列满载");
}

/**
 * @brief 建立到 cfg.host:cfg.port 的 TCP 连接。
 * @note  非阻塞 connect + select 实现可配置超时；成功后恢复阻塞模式，
 *        并设置 1 秒收发超时以便任务能周期性检查心跳与配置变化。
 */
static int connect_server(const tcp_cfg_t *cfg)
{
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port[8];
    snprintf(port, sizeof(port), "%u", (unsigned)cfg->port);
    if (getaddrinfo(cfg->host, port, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "DNS 解析失败: %s", cfg->host);
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (rc < 0) {
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        struct timeval tv = {
            .tv_sec  = CONFIG_RELAY_TCP_CONNECT_TIMEOUT_MS / 1000,
            .tv_usec = (CONFIG_RELAY_TCP_CONNECT_TIMEOUT_MS % 1000) * 1000
        };
        if (select(fd + 1, NULL, &wset, NULL, &tv) <= 0) { close(fd); return -1; }
        int soerr = 0; socklen_t slen = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen);
        if (soerr != 0) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, flags);
    struct timeval tmo = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof(tmo));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tmo, sizeof(tmo));
    return fd;
}

/**
 * @brief TCP Client 主任务：连接 → 上线 hello → 循环收发 / 心跳 / 重连。
 * @note  任何异常都会 close_socket 后等待 reconnect_ms 重试；
 *        s_force_reconnect 由 tcp_adapter_restart() 置位，用于配置热更新。
 */
static void tcp_client_task(void *arg)
{
    char *rx = malloc(CONFIG_RELAY_TCP_RX_BUFFER + 1);
    if (!rx) { ESP_LOGE(TAG, "接收缓冲分配失败"); vTaskDelete(NULL); return; }
    size_t rx_len = 0;

    for (;;) {
        tcp_cfg_t cfg = config_get()->tcp;         /* 值拷贝，避免配置撕裂 */
        if (!cfg.enabled || cfg.host[0] == 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        int fd = connect_server(&cfg);
        if (fd < 0) {
            ESP_LOGW(TAG, "连接 %s:%u 失败，%d ms 后重试", cfg.host, (unsigned)cfg.port, cfg.reconnect_ms);
            vTaskDelay(pdMS_TO_TICKS(cfg.reconnect_ms));
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_sock = fd;
        s_connected = true;
        s_force_reconnect = false;
        xSemaphoreGive(s_lock);
        s_last_io_ms = now_ms();
        ESP_LOGI(TAG, "已连接 TCP 服务器 %s:%u", cfg.host, (unsigned)cfg.port);

        char *hello = proto_build_hello();
        if (hello) {
            write_line(hello);
            free(hello);
        } else {
            close_socket();
            continue;
        }

        while (s_connected && !s_force_reconnect) {
            int n = recv(fd, rx + rx_len, CONFIG_RELAY_TCP_RX_BUFFER - rx_len, 0);
            if (n == 0) break;                       /* 对端关闭 */
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    /* 收超时：检查心跳与配置变化 */
                    tcp_cfg_t c = config_get()->tcp;
                    if (c.keepalive_s > 0 &&
                        now_ms() - s_last_io_ms > (int64_t)c.keepalive_s * 1000) {
                        if (write_line(": ping") < 0) break;
                    }
                    if (!c.enabled || strcmp(c.host, cfg.host) != 0 || c.port != cfg.port) {
                        s_force_reconnect = true;
                        break;
                    }
                    continue;
                }
                break;
            }
            rx_len += (size_t)n;
            s_last_io_ms = now_ms();
            /* 按换行切帧：一行一条 JSON，兼容 \r\n */
            char *start = rx;
            char *end = rx + rx_len;
            char *p = start;
            while (p < end) {
                if (*p == '\n' || *p == '\r') {
                    *p = 0;
                    if (p > start) submit_line(start);
                    start = p + 1;
                }
                p++;
            }
            size_t left = end > start ? (size_t)(end - start) : 0;
            if (left == CONFIG_RELAY_TCP_RX_BUFFER) {
                ESP_LOGW(TAG, "单行 JSON 超长，丢弃缓冲");
                left = 0;
            }
            if (left) memmove(rx, start, left);
            rx_len = left;
            rx[rx_len] = 0;
        }
        ESP_LOGW(TAG, "TCP 链路断开，准备重连");
        close_socket();
        rx_len = 0;
        vTaskDelay(pdMS_TO_TICKS(cfg.reconnect_ms));
    }
}

/** @brief 归一化层回投回调：把 ack/state/error 写回当前 TCP 服务器 */
void tcp_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u)
{
    (void)r; (void)l; (void)u;
    if (write_line(j) < 0) ESP_LOGW(TAG, "回投失败（链路已断开）");
}

/** @brief 主动上报广播回调；由 tcp.always_broadcast 控制是否推送 */
void tcp_adapter_broadcast(const char *json)
{
    if (!config_get()->tcp.always_broadcast) return;
    write_line(json);
}

/** @brief 当前链路是否已连接 */
bool tcp_adapter_connected(void) { return s_connected; }

/**
 * @brief 创建互斥锁与 TCP 任务，并向归一化层注册发送/广播回调。
 * @note  任务始终存在；未启用时每秒检查一次配置，因此控制台开启 TCP 后
 *        无需重启即可通过 tcp_adapter_restart() 立刻触发连接。
 */
esp_err_t tcp_adapter_start(void)
{
    if (s_task) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    proto_register_sender(PROTO_SRC_TCP, tcp_adapter_send, NULL);
    proto_register_broadcast(tcp_adapter_broadcast);
    if (xTaskCreate(tcp_client_task, "tcpcli", CONFIG_RELAY_TCP_TASK_STACK,
                    NULL, 4, &s_task) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "TCP Client 适配器就绪: %s",
             config_get()->tcp.enabled ? config_get()->tcp.host : "未启用");
    return ESP_OK;
}

/** @brief 配置热更新：强制当前链路断开并按新配置重连 */
esp_err_t tcp_adapter_restart(void)
{
    if (!s_task) return ESP_ERR_INVALID_STATE;
    s_force_reconnect = true;
    close_socket();
    return ESP_OK;
}
