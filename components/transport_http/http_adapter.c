/**
 * @file    http_adapter.c
 * @brief   adapters 层 / HTTP 管道：管理 REST API + 统一协议命令入口 + SSE 状态流。
 *
 * 四类端点：
 *   - 页面与登录：/ , /login , /api/login , /api/logout , /api/password
 *   - 配置与状态：/api/config(GET/POST) , /api/config/reset , /api/status ,
 *                 /api/reboot , /api/wifi/scan
 *   - 协议数据面：cmd_path(POST 命令) , state_path(GET 快照)
 *   - 主动上报：events_path(GET SSE)
 * 文本命令解析后异步入队并返回 QUEUED；兼容的 JSON 请求保留同步结果。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "adapters.h"
#include "config_store.h"
#include "auth.h"
#include "relay_proto.h"
#include "net_manager.h"
#include "web_ui.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "http_ad";
/* httpd 实例由本适配器创建，WS 适配器通过 http_adapter_server_handle() 复用 */
static httpd_handle_t s_server;
static QueueHandle_t s_sse;
static QueueHandle_t s_sse_requests;
static SemaphoreHandle_t s_sse_slot;

/**
 * @brief 按 content_len 读完请求体，返回 NUL 结尾的堆缓冲区。
 * @note  超过 RELAY_MAX_JSON 直接拒绝，避免大包打爆 ESP32-S3 堆。
 */
static char *read_body(httpd_req_t *req)
{
    int len = req->content_len;
    if (len <= 0 || len > RELAY_MAX_JSON) return NULL;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) { free(buf); return NULL; }
        got += r;
    }
    buf[len] = 0;
    return buf;
}

/** @brief 序列化并释放 cJSON 对象，减少调用点的模板代码 */
static char *dump_and_delete(cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/** @brief 发送 JSON 响应并接管/释放 json 指针（调用方不再 free） */
static esp_err_t send_json(httpd_req_t *req, int status, char *json)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_status(req, status == 200 ? "200 OK" : (status == 401 ? "401 Unauthorized" : "400 Bad Request"));
    esp_err_t e = httpd_resp_sendstr(req, json ? json : "{}");
    free(json);
    return e;
}

/** @brief 从 Cookie 头提取 SID= 后的 token（HttpOnly，前端 JS 不可读） */
static bool cookie_token(httpd_req_t *req, char *out, size_t n)
{
    char cookie[160] = {0};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) != ESP_OK) return false;
    char *p = strstr(cookie, "SID=");
    if (!p) return false;
    p += 4;
    char *e = strchr(p, ';');
    if (e) *e = 0;
    strncpy(out, p, n - 1);
    out[n - 1] = 0;
    return true;
}

/* 所有管理 API 的认证守卫 */
/**
 * @brief 管理面认证守卫；未通过时直接写出 401 与协议内错误码 3001。
 */
static bool guard(httpd_req_t *req)
{
    char tok[RELAY_TOKEN_BYTES*2+1];
    if (cookie_token(req, tok, sizeof(tok)) && auth_check_token(tok)) return true;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_sendstr(req, "{\"ok\":false,\"code\":3001,\"message\":\"unauthorized\"}");
    return false;
}

/** @brief 根路径：无有效会话 302 跳登录页，否则输出控制台 */
static esp_err_t root_handler(httpd_req_t *req)
{
    char tok[RELAY_TOKEN_BYTES*2+1];
    if (!cookie_token(req, tok, sizeof(tok)) || !auth_check_token(tok)) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "/login");
        return httpd_resp_sendstr(req, "");
    }
    return web_ui_send(req, "console");
}

/** @brief 输出登录页（无需认证） */
static esp_err_t login_page_handler(httpd_req_t *req)
{
    return web_ui_send(req, "login");
}

/**
 * @brief 校验账号口令，签发 HttpOnly SID Cookie 并返回 must_change 标志。
 */
static esp_err_t login_handler(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) return send_json(req, 400, strdup("{\"ok\":false,\"message\":\"bad body\"}"));
    cJSON *j = cJSON_Parse(body);
    free(body);
    cJSON *u = j ? cJSON_GetObjectItemCaseSensitive(j, "user") : NULL;
    cJSON *p = j ? cJSON_GetObjectItemCaseSensitive(j, "pass") : NULL;
    char token[RELAY_TOKEN_BYTES*2+1] = {0};
    esp_err_t e = (cJSON_IsString(u) && cJSON_IsString(p)) ?
                  auth_login(u->valuestring, p->valuestring, token, sizeof(token)) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(j);
    if (e != ESP_OK) return send_json(req, 401,
        strdup("{\"ok\":false,\"message\":\"账号或密码错误，或已被临时锁定\"}"));
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "SID=%s; HttpOnly; SameSite=Lax; Path=/; Max-Age=%d",
             token, config_get()->auth.token_ttl);
    httpd_resp_set_hdr(req, "Set-Cookie", hdr);
    auth_note_success_login();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddBoolToObject(r, "must_change", auth_must_change());
    return send_json(req, 200, dump_and_delete(r));
}

/** @brief 注销会话并清除 Cookie */
static esp_err_t logout_handler(httpd_req_t *req)
{
    char tok[RELAY_TOKEN_BYTES*2+1];
    if (cookie_token(req, tok, sizeof(tok))) auth_logout(tok);
    httpd_resp_set_hdr(req, "Set-Cookie", "SID=; Path=/; Max-Age=0");
    return send_json(req, 200, strdup("{\"ok\":true}"));
}

/** @brief 修改口令（需认证），成功后旧会话全部失效 */
static esp_err_t password_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    char *body = read_body(req);
    if (!body) return send_json(req, 400, strdup("{\"ok\":false}"));
    cJSON *j = cJSON_Parse(body);
    free(body);
    cJSON *o = j ? cJSON_GetObjectItemCaseSensitive(j, "old") : NULL;
    cJSON *n = j ? cJSON_GetObjectItemCaseSensitive(j, "new") : NULL;
    esp_err_t e = (cJSON_IsString(o) && cJSON_IsString(n)) ?
                  auth_change_password(o->valuestring, n->valuestring) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(j);
    if (e != ESP_OK) return send_json(req, 400,
        strdup("{\"ok\":false,\"message\":\"旧密码错误或新密码长度不足 6\"}"));
    return send_json(req, 200, strdup("{\"ok\":true,\"message\":\"密码已更新，请重新登录\"}"));
}

/** @brief 返回脱敏后的完整配置，供控制台表单回填 */
static esp_err_t config_get_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    return send_json(req, 200, dump_and_delete(config_to_json()));
}

/**
 * @brief 保存配置补丁并按"变化模块"做热应用。
 * @note  保存前对各分组做值快照，只有 memcmp 判定真的变化时才重配驱动 /
 *        重启 MQTT / 重连网络 / 提示重启 HTTP，避免点一次保存就断一次网。
 */
static esp_err_t config_post_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    char *body = read_body(req);
    if (!body) return send_json(req, 400, strdup("{\"ok\":false,\"message\":\"bad body\"}"));
    cJSON *patch = cJSON_Parse(body);
    free(body);
    if (!patch) return send_json(req, 400, strdup("{\"ok\":false,\"message\":\"invalid json\"}"));
    /* 保存前快照：只在实际发生变化的模块上做热应用，避免无谓断网/重连
     * 注意取的是值拷贝而非指针，因为 config_apply_patch 会原地替换全局快照 */
    const system_cfg_t *before = config_get();
    wifi_cfg_t  ow = before->wifi;   ip_cfg_t  oi = before->ip;
    mqtt_cfg_t  om = before->mqtt;   ws_cfg_t  os = before->ws;
    http_cfg_t  oh = before->http;   relay_cfg_t orr = before->relay;
    tcp_cfg_t   ot = before->tcp;

    char err[128] = {0};
    esp_err_t e = config_apply_patch(patch, err, sizeof(err));
    if (e != ESP_OK) {
        cJSON_Delete(patch);
        cJSON *r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", false);
        cJSON_AddStringToObject(r, "message", err);
        return send_json(req, 400, dump_and_delete(r));
    }
    const system_cfg_t *after = config_get();
    bool net_changed = (memcmp(&ow, &after->wifi, sizeof(ow)) != 0) ||
                       (memcmp(&oi, &after->ip,   sizeof(oi)) != 0);
    bool restart_http = (memcmp(&oh, &after->http, sizeof(oh)) != 0) ||
                        (memcmp(&os, &after->ws,   sizeof(os)) != 0);
    if (memcmp(&orr, &after->relay, sizeof(orr)) != 0) proto_request_relay_reconfigure();
    if (memcmp(&om,  &after->mqtt,  sizeof(om))  != 0) mqtt_adapter_restart();
    if (memcmp(&ot,  &after->tcp,   sizeof(ot))  != 0) tcp_adapter_restart();
    if (net_changed) net_manager_request_reconfigure();
    cJSON_Delete(patch);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddBoolToObject(r, "restart_http_required", restart_http);
    cJSON_AddBoolToObject(r, "network_reconfigure", net_changed);
    char ip[16]; net_manager_ip(ip, sizeof(ip));
    cJSON_AddStringToObject(r, "current_ip", ip);
    cJSON_AddBoolToObject(r, "ap_mode", net_manager_is_ap());
    return send_json(req, 200, dump_and_delete(r));
}

/** @brief 恢复出厂后延迟重启，先把 200 响应发回浏览器 */
static void delayed_restart(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

/** @brief 恢复出厂并安排重启 */
static esp_err_t reset_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    config_reset();
    esp_err_t e = send_json(req, 200, strdup("{\"ok\":true,\"message\":\"已恢复出厂，即将重启\"}"));
    xTaskCreate(delayed_restart, "restart", 2048, NULL, 3, NULL);
    return e;
}

/** @brief 控制台「重启设备」按钮：先把 200 响应发回，再延迟重启 */
static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    esp_err_t e = send_json(req, 200, strdup("{\"ok\":true,\"message\":\"设备正在重启\"}"));
    xTaskCreate(delayed_restart, "restart", 2048, NULL, 3, NULL);
    return e;
}

/**
 * @brief 扫描附近 AP，返回 SSID / RSSI / 加密方式，供 WiFi 页「搜索」使用。
 * @note  AP 配网模式下扫描可能返回错误，此处退化为返回空列表而不 abort。
 */
static esp_err_t wifi_scan_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    cJSON *r = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(r, "aps");
    uint16_t n = 0;
    wifi_mode_t old_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&old_mode);
    bool restore_mode = old_mode == WIFI_MODE_AP;
    esp_err_t scan_err = ESP_OK;
    if (restore_mode) scan_err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (scan_err == ESP_OK) scan_err = esp_wifi_scan_start(NULL, true);
    if (restore_mode) esp_wifi_set_mode(old_mode);
    if (scan_err == ESP_OK && esp_wifi_scan_get_ap_num(&n) == ESP_OK) {
        if (n > 20) n = 20;
        wifi_ap_record_t *rec = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
        if (rec) {
            uint16_t got = n;
            if (esp_wifi_scan_get_ap_records(&got, rec) == ESP_OK) {
                for (int i = 0; i < got; i++) {
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "ssid", (const char *)rec[i].ssid);
                    cJSON_AddNumberToObject(o, "rssi", rec[i].rssi);
                    cJSON_AddNumberToObject(o, "auth", rec[i].authmode);
                    cJSON_AddItemToArray(list, o);
                }
            }
            free(rec);
        }
    }
    return send_json(req, 200, dump_and_delete(r));
}

/* legacy scan implementation removed */
#if 0
    /* 异步扫描后轮询完成；不让 httpd handler 阻塞数秒，也不沿用旧扫描缓存。 */
    esp_err_t scan_err = esp_wifi_scan_start(NULL, false);
    if (scan_err == ESP_OK) {
        wifi_scan_status_t scan_status = WIFI_SCAN_RUNNING;
        for (int i = 0; i < 40 && scan_status == WIFI_SCAN_RUNNING; ++i) {
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_wifi_scan_get להש;
            esp_wifi_scan_get_ap_num(&n);
            if (n > 0) scan_status = WIFI_SCAN_DONE;
        }
        if (scan_status == WIFI_SCAN_DONE) {
        if (n > 20) n = 20;
        wifi_ap_record_t *rec = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
        if (rec) {
            uint16_t got = n;
            if (esp_wifi_scan_get_ap_records(&got, rec) == ESP_OK) {
                for (int i = 0; i < got; i++) {
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "ssid", (const char *)rec[i].ssid);
                    cJSON_AddNumberToObject(o, "rssi", rec[i].rssi);
                    cJSON_AddNumberToObject(o, "auth", rec[i].authmode);
                    cJSON_AddItemToArray(list, o);
                }
            }
            free(rec);
        }
        } else {
            /* 取结果接口可在扫描完成时成功但 AP 数量为 0；返回可读状态。 */
            wifi_ap_record_t probe[1]; uint16_t got = 1;
            if (esp_wifi_scan_get_ap_records(&got, probe) == ESP_OK && got > 0) {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "ssid", (const char *)probe[0].ssid);
                cJSON_AddNumberToObject(o, "rssi", probe[0].rssi);
                cJSON_AddNumberToObject(o, "auth", probe[0].authmode);
                cJSON_AddItemToArray(list, o);
            }
        }
    }
    return send_json(req, 200, dump_and_delete(r));
#endif


/**
 * @brief 设备运行信息：IP / dev / AP 模式 / RSSI / 运行时长 / 空闲堆 / 各通道启用状态。
 */
static esp_err_t status_handler(httpd_req_t *req)
{
    if (!guard(req)) return ESP_OK;
    cJSON *r = cJSON_CreateObject();
    char ip[16]; net_manager_ip(ip, sizeof(ip));
    cJSON_AddStringToObject(r, "ip", ip);
    esp_netif_ip_info_t ip_info = {0};
    if (net_manager_get_ip_info(&ip_info) == ESP_OK) {
        char gw[16], mask[16];
        snprintf(gw, sizeof(gw), IPSTR, IP2STR(&ip_info.gw));
        snprintf(mask, sizeof(mask), IPSTR, IP2STR(&ip_info.netmask));
        cJSON_AddStringToObject(r, "gateway", gw);
        cJSON_AddStringToObject(r, "netmask", mask);
        esp_netif_dns_info_t dns = {0};
        if (net_manager_get_dns_info(&dns) == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4) {
            char dns_s[16];
            snprintf(dns_s, sizeof(dns_s), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
            cJSON_AddStringToObject(r, "dns", dns_s);
        }
    }
    cJSON_AddStringToObject(r, "dev", proto_dev_id());
    cJSON_AddBoolToObject(r, "ap_mode", net_manager_is_ap());
    cJSON_AddBoolToObject(r, "connected", net_manager_connected());
    cJSON_AddNumberToObject(r, "rssi", net_manager_rssi());
    cJSON_AddNumberToObject(r, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(r, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(r, "proto", RELAY_PROTO_VER);
    cJSON_AddStringToObject(r, "fw", RELAY_FW_VER);
    cJSON_AddStringToObject(r, "name", CONFIG_RELAY_CONTRACT_DEVICE_NAME);
    cJSON_AddStringToObject(r, "model", "esp32-S3 Relay");
    cJSON_AddStringToObject(r, "hostname", config_get()->wifi.hostname);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macstr[18] = {0};
    snprintf(macstr, sizeof(macstr), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    cJSON_AddStringToObject(r, "mac", macstr);
    cJSON_AddNumberToObject(r, "channels", config_get()->relay.count);
    cJSON_AddBoolToObject(r, "mqtt", config_get()->mqtt.enabled);
    cJSON_AddBoolToObject(r, "ws", config_get()->ws.enabled);
    cJSON_AddBoolToObject(r, "http", config_get()->http.enabled);
    cJSON_AddBoolToObject(r, "tcp", config_get()->tcp.enabled);
    cJSON_AddBoolToObject(r, "tcp_connected", tcp_adapter_connected());
    return send_json(req, 200, dump_and_delete(r));
}

/**
 * @brief 文本模式即刻确认入队，旧 JSON 模式等待 state/error 应答。
 * @note  两种模式都由 relay 任务执行。
 */
static esp_err_t relay_cmd_handler(httpd_req_t *req)
{
    if (config_get()->http.require_token && !guard(req)) return ESP_OK;
    char *body = read_body(req);
    if (!body) return send_json(req, 400, proto_error_json(1006, NULL, "body too large or empty"));
    char content_type[64] = {0};
    bool text_mode = httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) == ESP_OK &&
                     strncmp(content_type, "text/plain", 10) == 0;
    if (text_mode) {
        char err[128] = {0};
        cJSON *text_root = proto_text_command(body, err, sizeof(err));
        free(body);
        if (!text_root) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, err[0] ? err : "ERR 1001 invalid command\n");
        }
        cmd_envelope_t text_env = {0};
        text_env.route.src = PROTO_SRC_HTTP;
        text_env.route.text_mode = true;
        text_env.root = text_root;
        if (proto_submit(&text_env) != ESP_OK) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "ERR 4004 command queue full\n");
        }
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "QUEUED\n");
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) return send_json(req, 400, proto_error_json(1001, NULL, "check JSON syntax"));
    cmd_envelope_t env = {0};
    env.route.src = PROTO_SRC_HTTP;
    env.root = root;
    char *out = NULL;
    proto_submit_sync(&env, &out);   /* root 所有权已交给 relay 任务 */
    return send_json(req, 200, out);
}

/** @brief GET 全量状态快照（event:snapshot），用于前端初始化与状态自愈 */
static esp_err_t state_handler(httpd_req_t *req)
{
    if (config_get()->http.require_token && !guard(req)) return ESP_OK;
    return send_json(req, 200, proto_build_snapshot(PROTO_EV_SNAPSHOT, NULL, "http"));
}

/** @brief 在 HTTP 服务任务内更新 SSE socket 的 LRU 计数。 */
static void sse_touch_lru(void *arg)
{
    httpd_sess_update_lru_counter(s_server, (int)(intptr_t)arg);
}

/** @brief 在独立任务中发送 SSE 帧，最长 30 秒后由浏览器重连。 */
static void sse_stream(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req);
    httpd_resp_set_type(req, "text/event-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    if (httpd_resp_sendstr_chunk(req, "retry: 3000\n\n") != ESP_OK) return;
    char *hello = proto_build_hello();
    if (hello) {
        esp_err_t err = httpd_resp_sendstr_chunk(req, "data: ");
        if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, hello);
        free(hello);
        if (err != ESP_OK || httpd_resp_sendstr_chunk(req, "\n\n") != ESP_OK) return;
    }

    const int64_t deadline = esp_timer_get_time() + 30000000;
    while (esp_timer_get_time() < deadline) {
        char *msg = NULL;
        if (xQueueReceive(s_sse, &msg, pdMS_TO_TICKS(CONFIG_RELAY_HTTP_SSE_KEEPALIVE_MS)) == pdTRUE) {
            esp_err_t err = httpd_resp_sendstr_chunk(req, "data: ");
            if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, msg);
            free(msg);
            if (err != ESP_OK || httpd_resp_sendstr_chunk(req, "\n\n") != ESP_OK) return;
        } else if (httpd_resp_sendstr_chunk(req, ": ka\n\n") != ESP_OK) {
            return;
        }
        httpd_queue_work(req->handle, sse_touch_lru, (void *)(intptr_t)fd);
    }
    httpd_resp_send_chunk(req, NULL, 0);
}

/** @brief 消费异步 SSE 请求，结束后归还 httpd 的会话。 */
static void sse_task(void *arg)
{
    httpd_req_t *req;
    while (xQueueReceive(s_sse_requests, &req, portMAX_DELAY) == pdTRUE) {
        sse_stream(req);
        httpd_req_async_handler_complete(req);
        xSemaphoreGive(s_sse_slot);
    }
    vTaskDelete(NULL);
}

/** @brief 移交 SSE 长连接，使 HTTP 服务任务能继续处理控制 POST。 */
static esp_err_t sse_handler(httpd_req_t *req)
{
    if (config_get()->http.require_token && !guard(req)) return ESP_OK;
    if (xSemaphoreTake(s_sse_slot, 0) != pdTRUE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "SSE subscriber already connected");
    }
    httpd_req_t *async_req;
    esp_err_t err = httpd_req_async_handler_begin(req, &async_req);
    if (err != ESP_OK) {
        xSemaphoreGive(s_sse_slot);
        return err;
    }
    /* 槽位只允许一个订阅者，故请求队列此时必为空。 */
    xQueueOverwrite(s_sse_requests, &async_req);
    return ESP_OK;
}

/**
 * @brief 广播回调：把上行 JSON 复制一份推入 SSE 队列。
 * @note  队列满时丢弃最旧消息再重试，保证 newest-first 的实时性；
 *        消息所有权在此转交队列，由 sse_handler 负责 free。
 */
void http_adapter_sse_push(const char *json)
{
    if (!s_sse) return;
    char *s = strdup(json);
    if (!s) return;
    if (xQueueSend(s_sse, &s, 0) != pdTRUE) {
        char *old = NULL;
        if (xQueueReceive(s_sse, &old, 0) == pdTRUE) free(old);
        if (xQueueSend(s_sse, &s, 0) != pdTRUE) free(s);
    }
}

/* 注册即可；HTTP 实际走 submit_sync，此回调仅作兜底 */
/**
 * @brief 注册给归一化层的回投回调，HTTP 实际走同步响应体，这里只作兜底空实现。
 */
void http_adapter_send(const reply_route_t *r, const char *j, size_t l, void *u)
{
    (void)r; (void)j; (void)l; (void)u;
}

/**
 * @brief URI 注册宏：构造 httpd_uri_t 并断言注册成功。
 * @note  参数名刻意用 mth 而非 method，否则预处理会连 httpd_uri_t.method
 *        字段名一起替换（曾导致编译错误的真实坑）。
 */
#define REG(path, mth, fn) do { \
    httpd_uri_t u = { .uri = path, .method = mth, .handler = fn, .user_ctx = NULL }; \
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_server, &u)); \
} while (0)

/** @brief 新连接关闭 Nagle，适用于常规响应和 SSE 小包。 */
static esp_err_t http_socket_open(httpd_handle_t server, int fd)
{
    int enable = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable)) != 0)
        ESP_LOGW(TAG, "Failed to set TCP_NODELAY on socket %d", fd);
    return ESP_OK;
}

/**
 * @brief 创建 SSE 队列、启动 httpd、注册全部 URI，并注册发送/广播回调。
 * @note  路径取自配置，因此 cmd/state/events 端点可在控制台自定义。
 */
esp_err_t http_adapter_start(void)
{
    s_sse = xQueueCreate(16, sizeof(char *));
    s_sse_requests = xQueueCreate(1, sizeof(httpd_req_t *));
    s_sse_slot = xSemaphoreCreateBinary();
    if (!s_sse || !s_sse_requests || !s_sse_slot) return ESP_ERR_NO_MEM;
    xSemaphoreGive(s_sse_slot);
    if (xTaskCreate(sse_task, "http_sse", 4096, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = CONFIG_RELAY_HTTP_MAX_URI_HANDLERS;
    cfg.max_open_sockets = CONFIG_LWIP_MAX_SOCKETS >= 16 ? 12 : CONFIG_LWIP_MAX_SOCKETS - 4;
    cfg.stack_size = 12 * 1024;
    cfg.lru_purge_enable = true;
    cfg.keep_alive_enable = true;
    cfg.open_fn = http_socket_open;
    ESP_ERROR_CHECK(httpd_start(&s_server, &cfg));

    const http_cfg_t *h = &config_get()->http;
    REG("/",            HTTP_GET,  root_handler);
    REG("/login",       HTTP_GET,  login_page_handler);
    REG("/api/login",   HTTP_POST, login_handler);
    REG("/api/logout",  HTTP_POST, logout_handler);
    REG("/api/password",HTTP_POST, password_handler);
    REG("/api/config",  HTTP_GET,  config_get_handler);
    REG("/api/config",  HTTP_POST, config_post_handler);
    REG("/api/config/reset", HTTP_POST, reset_handler);
    REG("/api/reboot",  HTTP_POST, reboot_handler);
    REG("/api/wifi/scan", HTTP_GET, wifi_scan_handler);
    REG("/api/status",  HTTP_GET,  status_handler);
    REG(h->cmd_path,    HTTP_POST, relay_cmd_handler);
    REG(h->state_path,  HTTP_GET,  state_handler);
    REG(h->events_path, HTTP_GET,  sse_handler);

    proto_register_sender(PROTO_SRC_HTTP, http_adapter_send, NULL);
    proto_register_broadcast(PROTO_SRC_HTTP, http_adapter_sse_push);
    char ip[16]; net_manager_ip(ip, sizeof(ip));
    ESP_LOGI(TAG, "HTTP 服务器启动: http://%s/  (命令端点 %s)", ip, h->cmd_path);
    return ESP_OK;
}

/** @brief 供 WS 适配器复用同一个 httpd 实例 */
httpd_handle_t http_adapter_server_handle(void) { return s_server; }
