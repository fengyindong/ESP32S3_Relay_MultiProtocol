/**
 * @file    config_store.c
 * @brief   system 层：NVS 配置存储、schema 校验、部分更新与脱敏导出。
 *
 * 全局唯一 system_cfg_t 快照 s_cfg 由 s_lock 保护写入；读取通过 config_get()
 * 返回只读指针。配置 blob 的布局变化必须提升 cfg_ver，否则载入时判为无效并回落默认值。
 * 控制台的 PATCH 语义由 config_apply_patch() 实现：先在 next 副本上改、全部校验
 * 通过后才整体赋值并落盘，避免出现"写了一半的非法配置"。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "config_store.h"
#include "auth.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "config";
static system_cfg_t s_cfg;
static nvs_handle_t s_nvs;
static SemaphoreHandle_t s_lock;

static int enabled_external_transports(const system_cfg_t *c)
{
    return (c->mqtt.enabled ? 1 : 0) + (c->tcp.enabled ? 1 : 0) +
           (c->ws.enabled ? 1 : 0);
}

/**
 * @brief 出厂默认配置。
 * @note  WiFi ssid 留空是刻意为之：net_manager 据此判断为"未配网"并开启 SoftAP 热点。
 */
static void set_defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.cfg_ver = 3;
    /* WiFi 留空 = 首次启动进入 SoftAP 配网模式 */
    strncpy(s_cfg.wifi.hostname, "relay-s3", sizeof(s_cfg.wifi.hostname) - 1);

    s_cfg.ip.mode = IP_MODE_DHCP;
    strncpy(s_cfg.ip.addr, "192.168.1.50", sizeof(s_cfg.ip.addr) - 1);
    strncpy(s_cfg.ip.gw,   "192.168.1.1",  sizeof(s_cfg.ip.gw) - 1);
    strncpy(s_cfg.ip.mask, "255.255.255.0",sizeof(s_cfg.ip.mask) - 1);
    strncpy(s_cfg.ip.dns,  "192.168.1.1",  sizeof(s_cfg.ip.dns) - 1);

    strncpy(s_cfg.auth.user, RELAY_DEFAULT_USER, sizeof(s_cfg.auth.user) - 1);
    s_cfg.auth.must_change = true;
    s_cfg.auth.token_ttl = 1800;

    s_cfg.mqtt.enabled = false;
    strncpy(s_cfg.mqtt.uri, "mqtt://192.168.1.10:1883", sizeof(s_cfg.mqtt.uri) - 1);
    strncpy(s_cfg.mqtt.cmd_topic,   "relay/cmd",   sizeof(s_cfg.mqtt.cmd_topic) - 1);
    strncpy(s_cfg.mqtt.state_topic, "relay/state", sizeof(s_cfg.mqtt.state_topic) - 1);
    s_cfg.mqtt.qos = 1;
    s_cfg.mqtt.always_broadcast = true;

    s_cfg.ws.enabled = false;
    s_cfg.ws.mode = WS_MODE_SERVER;
    strncpy(s_cfg.ws.uri, "ws://192.168.1.10:9000/ws", sizeof(s_cfg.ws.uri) - 1);
    strncpy(s_cfg.ws.path, "/ws", sizeof(s_cfg.ws.path) - 1);
    strncpy(s_cfg.ws.subprotocol, "relay.v2", sizeof(s_cfg.ws.subprotocol) - 1);

    s_cfg.http.enabled = true;
    strncpy(s_cfg.http.cmd_path,    "/api/relay",  sizeof(s_cfg.http.cmd_path) - 1);
    strncpy(s_cfg.http.state_path,  "/api/state",  sizeof(s_cfg.http.state_path) - 1);
    strncpy(s_cfg.http.events_path, "/api/events", sizeof(s_cfg.http.events_path) - 1);
    s_cfg.http.require_token = true;

    /* TCP Client：默认关闭，页面填好服务器后启用；按行分帧收发 v2 JSON */
    s_cfg.tcp.enabled = false;
    strncpy(s_cfg.tcp.host, "192.168.1.10", sizeof(s_cfg.tcp.host) - 1);
    s_cfg.tcp.port = 9000;
    s_cfg.tcp.reconnect_ms = 3000;
    s_cfg.tcp.keepalive_s = 60;
    s_cfg.tcp.always_broadcast = true;
    strncpy(s_cfg.tcp.client_id, "relay-s3", sizeof(s_cfg.tcp.client_id) - 1);

    s_cfg.offline_reboot_min = 0;   /* 0 = 关闭断网自动重启 */

    static const uint8_t def_gpio[RELAY_MAX_CH] = {4, 5, 6, 7, 15, 16, 17, 18};
    memcpy(s_cfg.relay.gpios, def_gpio, sizeof(def_gpio));
    s_cfg.relay.count = 8;
    strncpy(s_cfg.relay.restore, "last", sizeof(s_cfg.relay.restore) - 1);
    s_cfg.relay.min_interval_ms = 200;
    s_cfg.relay.report_change = true;
    s_cfg.relay.active_low = false;
    s_cfg.relay.interlock[0][0] = 1;
    s_cfg.relay.interlock[0][1] = 2;
    s_cfg.relay.interlock_groups = 1;
}

/** @brief 严格四段十进制 IPv4 校验，拒绝尾随字符与越界数值 */
static bool valid_ipv4(const char *s)
{
    int a, b, c, d; char extra = 0;
    if (!s || sscanf(s, "%d.%d.%d.%d%c", &a, &b, &c, &d, &extra) != 4) return false;
    return a >= 0 && a <= 255 && b >= 0 && b <= 255 &&
           c >= 0 && c <= 255 && d >= 0 && d <= 255;
}

/** @brief 补丁辅助：仅当字段是字符串时拷贝，并强制 NUL 结尾 */
static void cp(char *dst, size_t n, cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        strncpy(dst, it->valuestring, n - 1);
        dst[n - 1] = 0;
    }
}
/** @brief 补丁辅助：布尔或数字（非 0 为真） */
static void cb(bool *dst, cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(it)) *dst = cJSON_IsTrue(it);
    else if (cJSON_IsNumber(it)) *dst = (it->valueint != 0);
}
/** @brief 补丁辅助：仅当字段是数字时写入 */
static void ci(int *dst, cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) *dst = it->valueint;
}

/**
 * @brief 初始化 NVS、创建互斥锁并载入配置。
 * @note  NVS 无空闲页/版本变化时擦除后重试；blob 长度或 cfg_ver 不匹配即视为无效配置。
 */
esp_err_t config_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    s_lock = xSemaphoreCreateMutex();
    set_defaults();
    ESP_ERROR_CHECK(nvs_open("relay_cfg", NVS_READWRITE, &s_nvs));
    size_t len = sizeof(s_cfg);
    if (nvs_get_blob(s_nvs, "config", &s_cfg, &len) == ESP_OK &&
        s_cfg.cfg_ver == 3 && len == sizeof(s_cfg)) {
        if (enabled_external_transports(&s_cfg) > 1) {
            ESP_LOGW(TAG, "检测到多个通信通道已启用，按 MQTT、TCP、WebSocket 顺序保留一个");
            if (s_cfg.mqtt.enabled) {
                s_cfg.tcp.enabled = false;
                s_cfg.ws.enabled = false;
            } else if (s_cfg.tcp.enabled) {
                s_cfg.ws.enabled = false;
            }
            ESP_ERROR_CHECK(config_save());
        }
        ESP_LOGI(TAG, "配置已从 NVS 载入");
    } else {
        ESP_LOGW(TAG, "无有效配置，使用默认值（首次启动进入 AP 配网）");
        set_defaults();
        config_save();
    }
    return ESP_OK;
}

/** @brief 返回全局只读配置快照（禁止修改/释放） */
const system_cfg_t *config_get(void) { return &s_cfg; }

/** @brief 加互斥锁写 blob 并 commit，保证多任务调用不撕裂 */
esp_err_t config_save(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = nvs_set_blob(s_nvs, "config", &s_cfg, sizeof(s_cfg));
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t config_set_must_change_from_auth(bool v)
{
    s_cfg.auth.must_change = v;
    return config_save();
}

/**
 * @brief 判断补丁是否触及某个配置分组（兼容顶层键与 protocols 子对象）。
 * @note  HTTP 配置端点据此决定哪些模块需要热应用，避免每次保存都断网重连。
 */
bool config_has_key(cJSON *patch, const char *key)
{
    if (!patch) return false;
    if (cJSON_GetObjectItemCaseSensitive(patch, key)) return true;
    cJSON *p = cJSON_GetObjectItemCaseSensitive(patch, "protocols");
    return p && cJSON_GetObjectItemCaseSensitive(p, key) != NULL;
}

/** @brief 端点路径必须以 / 开头且不能超长 */
static bool check_path(const char *p, char *err, size_t n, const char *name)
{
    if (p[0] != '/' || strlen(p) >= RELAY_PATH_LEN) {
        snprintf(err, n, "%s 必须以 / 开头且长度合法", name);
        return false;
    }
    return true;
}

/**
 * @brief 按补丁部分更新配置：复制 → 逐字段覆盖 → 统一校验 → 整体赋值 → 落盘。
 * @note  协议字段位于 "protocols" 子对象；密码类字段为空字符串时保持不变的策略
 *        由前端配合"脱敏占位符"实现（导出为 ********，前端不回写即可保留）。
 */
esp_err_t config_apply_patch(cJSON *patch, char *err, size_t errlen)
{
    if (!cJSON_IsObject(patch)) { snprintf(err, errlen, "配置必须是 JSON 对象"); return ESP_ERR_INVALID_ARG; }
    system_cfg_t next = s_cfg;
    if (err) err[0] = 0;

    cJSON *wifi = cJSON_GetObjectItemCaseSensitive(patch, "wifi");
    if (cJSON_IsObject(wifi)) {
        cp(next.wifi.ssid, sizeof(next.wifi.ssid), wifi, "ssid");
        cp(next.wifi.password, sizeof(next.wifi.password), wifi, "password");
        cp(next.wifi.hostname, sizeof(next.wifi.hostname), wifi, "hostname");
    }
    cJSON *ip = cJSON_GetObjectItemCaseSensitive(patch, "ip");
    if (cJSON_IsObject(ip)) {
        cJSON *m = cJSON_GetObjectItemCaseSensitive(ip, "mode");
        if (cJSON_IsString(m)) next.ip.mode = (strcmp(m->valuestring, "static") == 0) ? IP_MODE_STATIC : IP_MODE_DHCP;
        else if (cJSON_IsNumber(m)) next.ip.mode = m->valueint ? IP_MODE_STATIC : IP_MODE_DHCP;
        cJSON *st = cJSON_GetObjectItemCaseSensitive(ip, "static");
        if (cJSON_IsObject(st)) {
            cp(next.ip.addr, sizeof(next.ip.addr), st, "addr");
            cp(next.ip.gw,   sizeof(next.ip.gw),   st, "gw");
            cp(next.ip.mask, sizeof(next.ip.mask), st, "mask");
            cp(next.ip.dns,  sizeof(next.ip.dns),  st, "dns");
        }
    }
    cJSON *auth = cJSON_GetObjectItemCaseSensitive(patch, "auth");
    if (cJSON_IsObject(auth)) {
        cp(next.auth.user, sizeof(next.auth.user), auth, "user");
        ci(&next.auth.token_ttl, auth, "token_ttl");
    }
    cJSON *prot = cJSON_GetObjectItemCaseSensitive(patch, "protocols");

    cJSON *mq = prot ? cJSON_GetObjectItemCaseSensitive(prot, "mqtt") : NULL;
    if (cJSON_IsObject(mq)) {
        cb(&next.mqtt.enabled, mq, "enabled");
        cb(&next.mqtt.retain, mq, "retain");
        cb(&next.mqtt.always_broadcast, mq, "always_broadcast");
        cp(next.mqtt.uri, sizeof(next.mqtt.uri), mq, "uri");
        cp(next.mqtt.user, sizeof(next.mqtt.user), mq, "user");
        cp(next.mqtt.password, sizeof(next.mqtt.password), mq, "password");
        cp(next.mqtt.cmd_topic, sizeof(next.mqtt.cmd_topic), mq, "cmd_topic");
        cp(next.mqtt.state_topic, sizeof(next.mqtt.state_topic), mq, "state_topic");
        ci(&next.mqtt.qos, mq, "qos");
    }
    cJSON *ws = prot ? cJSON_GetObjectItemCaseSensitive(prot, "ws") : NULL;
    if (cJSON_IsObject(ws)) {
        cb(&next.ws.enabled, ws, "enabled");
        cp(next.ws.uri, sizeof(next.ws.uri), ws, "uri");
        cp(next.ws.path, sizeof(next.ws.path), ws, "path");
        cp(next.ws.subprotocol, sizeof(next.ws.subprotocol), ws, "subprotocol");
        cJSON *m = cJSON_GetObjectItemCaseSensitive(ws, "mode");
        if (cJSON_IsString(m)) next.ws.mode = (strcmp(m->valuestring, "client") == 0) ? WS_MODE_CLIENT : WS_MODE_SERVER;
    }
    cJSON *hp = prot ? cJSON_GetObjectItemCaseSensitive(prot, "http") : NULL;
    if (cJSON_IsObject(hp)) {
        cb(&next.http.enabled, hp, "enabled");
        cb(&next.http.require_token, hp, "require_token");
        cp(next.http.cmd_path, sizeof(next.http.cmd_path), hp, "cmd_path");
        cp(next.http.state_path, sizeof(next.http.state_path), hp, "state_path");
        cp(next.http.events_path, sizeof(next.http.events_path), hp, "events_path");
    }
    /* TCP Client 属于 protocols 分组，与 MQTT/WS/HTTP 并列为第四条运输管道 */
    cJSON *tc = prot ? cJSON_GetObjectItemCaseSensitive(prot, "tcp") : NULL;
    if (cJSON_IsObject(tc)) {
        cb(&next.tcp.enabled, tc, "enabled");
        cb(&next.tcp.always_broadcast, tc, "always_broadcast");
        cp(next.tcp.host, sizeof(next.tcp.host), tc, "host");
        cp(next.tcp.client_id, sizeof(next.tcp.client_id), tc, "client_id");
        ci(&next.tcp.reconnect_ms, tc, "reconnect_ms");
        ci(&next.tcp.keepalive_s, tc, "keepalive_s");
        int pnum = 0; ci(&pnum, tc, "port");
        if (pnum > 0) next.tcp.port = (uint16_t)pnum;
    }
    /* 系统级杂项：断网自动重启阈值（0 关闭），由 net_manager 的守护任务执行 */
    cJSON *sy = cJSON_GetObjectItemCaseSensitive(patch, "system");
    if (cJSON_IsObject(sy)) ci(&next.offline_reboot_min, sy, "offline_reboot_min");

    cJSON *rl = cJSON_GetObjectItemCaseSensitive(patch, "relay");
    if (cJSON_IsObject(rl)) {
        ci(&next.relay.count, rl, "count");
        ci(&next.relay.min_interval_ms, rl, "min_interval_ms");
        cb(&next.relay.report_change, rl, "report_change");
        cb(&next.relay.active_low, rl, "active_low");
        cp(next.relay.restore, sizeof(next.relay.restore), rl, "restore");
        cJSON *g = cJSON_GetObjectItemCaseSensitive(rl, "gpios");
        if (cJSON_IsArray(g)) {
            int i = 0;
            cJSON *e = NULL;
            cJSON_ArrayForEach(e, g) {
                if (i < RELAY_MAX_CH && cJSON_IsNumber(e)) next.relay.gpios[i++] = (uint8_t)e->valueint;
            }
        }
        cJSON *il = cJSON_GetObjectItemCaseSensitive(rl, "interlock");
        if (cJSON_IsArray(il)) {
            int n = 0; cJSON *e = NULL;
            cJSON_ArrayForEach(e, il) {
                if (n < RELAY_MAX_CH && cJSON_IsArray(e) && cJSON_GetArraySize(e) >= 2) {
                    next.relay.interlock[n][0] = (uint8_t)cJSON_GetArrayItem(e, 0)->valueint;
                    next.relay.interlock[n][1] = (uint8_t)cJSON_GetArrayItem(e, 1)->valueint;
                    n++;
                }
            }
            next.relay.interlock_groups = n;
        }
    }

    /* ---- 统一校验：任何一项不过都不写 NVS，错误信息回显到控制台 ---- */
    if (next.relay.count < 1 || next.relay.count > RELAY_MAX_CH) {
        snprintf(err, errlen, "relay.count 必须在 1..%d", RELAY_MAX_CH); return ESP_ERR_INVALID_ARG;
    }
    if (next.mqtt.qos < 0 || next.mqtt.qos > 2) {
        snprintf(err, errlen, "mqtt.qos 必须是 0/1/2"); return ESP_ERR_INVALID_ARG;
    }
    if (next.auth.token_ttl < 60 || next.auth.token_ttl > 86400) {
        snprintf(err, errlen, "auth.token_ttl 必须在 60..86400"); return ESP_ERR_INVALID_ARG;
    }
    if (next.ip.mode == IP_MODE_STATIC &&
        (!valid_ipv4(next.ip.addr) || !valid_ipv4(next.ip.gw) ||
         !valid_ipv4(next.ip.mask) || !valid_ipv4(next.ip.dns))) {
        snprintf(err, errlen, "静态 IP/网关/掩码/DNS 格式不合法"); return ESP_ERR_INVALID_ARG;
    }
    if (next.tcp.port == 0 ||
        next.tcp.reconnect_ms < 1000 || next.tcp.reconnect_ms > 60000 ||
        next.tcp.keepalive_s < 0 || next.tcp.keepalive_s > 3600 ||
        strlen(next.tcp.host) >= sizeof(next.tcp.host)) {
        snprintf(err, errlen, "tcp 端口/重连间隔/心跳/主机地址不合法"); return ESP_ERR_INVALID_ARG;
    }
    if (enabled_external_transports(&next) > 1) {
        snprintf(err, errlen, "MQTT、TCP 和 WebSocket 只能启用一个通信通道");
        return ESP_ERR_INVALID_ARG;
    }
    if (next.offline_reboot_min < 0 || next.offline_reboot_min > 1440) {
        snprintf(err, errlen, "断网重启阈值必须在 0..1440 分钟"); return ESP_ERR_INVALID_ARG;
    }
    if (!check_path(next.http.cmd_path, err, errlen, "http.cmd_path") ||
        !check_path(next.http.state_path, err, errlen, "http.state_path") ||
        !check_path(next.http.events_path, err, errlen, "http.events_path") ||
        !check_path(next.ws.path, err, errlen, "ws.path")) return ESP_ERR_INVALID_ARG;

    s_cfg = next;
    return config_save();
}

/** @brief 导出配置；WiFi 密码与 MQTT 密码统一替换为 ******** 后下发 */
cJSON *config_to_json(void)
{
    const system_cfg_t *c = &s_cfg;
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "cfg_ver", c->cfg_ver);

    cJSON *w = cJSON_AddObjectToObject(r, "wifi");
    cJSON_AddStringToObject(w, "ssid", c->wifi.ssid);
    cJSON_AddStringToObject(w, "password", c->wifi.password[0] ? "********" : "");
    cJSON_AddStringToObject(w, "hostname", c->wifi.hostname);

    cJSON *ip = cJSON_AddObjectToObject(r, "ip");
    cJSON_AddStringToObject(ip, "mode", c->ip.mode == IP_MODE_STATIC ? "static" : "dhcp");
    cJSON *st = cJSON_AddObjectToObject(ip, "static");
    cJSON_AddStringToObject(st, "addr", c->ip.addr);
    cJSON_AddStringToObject(st, "gw", c->ip.gw);
    cJSON_AddStringToObject(st, "mask", c->ip.mask);
    cJSON_AddStringToObject(st, "dns", c->ip.dns);

    cJSON *a = cJSON_AddObjectToObject(r, "auth");
    cJSON_AddStringToObject(a, "user", c->auth.user);
    cJSON_AddBoolToObject(a, "must_change", c->auth.must_change);
    cJSON_AddNumberToObject(a, "token_ttl", c->auth.token_ttl);

    cJSON *p = cJSON_AddObjectToObject(r, "protocols");
    cJSON *m = cJSON_AddObjectToObject(p, "mqtt");
    cJSON_AddBoolToObject(m, "enabled", c->mqtt.enabled);
    cJSON_AddStringToObject(m, "uri", c->mqtt.uri);
    cJSON_AddStringToObject(m, "user", c->mqtt.user);
    cJSON_AddStringToObject(m, "password", c->mqtt.password[0] ? "********" : "");
    cJSON_AddStringToObject(m, "cmd_topic", c->mqtt.cmd_topic);
    cJSON_AddStringToObject(m, "state_topic", c->mqtt.state_topic);
    cJSON_AddNumberToObject(m, "qos", c->mqtt.qos);
    cJSON_AddBoolToObject(m, "retain", c->mqtt.retain);
    cJSON_AddBoolToObject(m, "always_broadcast", c->mqtt.always_broadcast);

    cJSON *ws = cJSON_AddObjectToObject(p, "ws");
    cJSON_AddBoolToObject(ws, "enabled", c->ws.enabled);
    cJSON_AddStringToObject(ws, "mode", c->ws.mode == WS_MODE_CLIENT ? "client" : "server");
    cJSON_AddStringToObject(ws, "uri", c->ws.uri);
    cJSON_AddStringToObject(ws, "path", c->ws.path);
    cJSON_AddStringToObject(ws, "subprotocol", c->ws.subprotocol);

    cJSON *h = cJSON_AddObjectToObject(p, "http");
    cJSON_AddBoolToObject(h, "enabled", c->http.enabled);
    cJSON_AddStringToObject(h, "cmd_path", c->http.cmd_path);
    cJSON_AddStringToObject(h, "state_path", c->http.state_path);
    cJSON_AddStringToObject(h, "events_path", c->http.events_path);
    cJSON_AddBoolToObject(h, "require_token", c->http.require_token);

    cJSON *t = cJSON_AddObjectToObject(p, "tcp");
    cJSON_AddBoolToObject(t, "enabled", c->tcp.enabled);
    cJSON_AddStringToObject(t, "host", c->tcp.host);
    cJSON_AddNumberToObject(t, "port", c->tcp.port);
    cJSON_AddNumberToObject(t, "reconnect_ms", c->tcp.reconnect_ms);
    cJSON_AddNumberToObject(t, "keepalive_s", c->tcp.keepalive_s);
    cJSON_AddBoolToObject(t, "always_broadcast", c->tcp.always_broadcast);
    cJSON_AddStringToObject(t, "client_id", c->tcp.client_id);

    cJSON *sy = cJSON_AddObjectToObject(r, "system");
    cJSON_AddNumberToObject(sy, "offline_reboot_min", c->offline_reboot_min);

    cJSON *rl = cJSON_AddObjectToObject(r, "relay");
    cJSON_AddNumberToObject(rl, "count", c->relay.count);
    cJSON_AddStringToObject(rl, "restore", c->relay.restore);
    cJSON_AddNumberToObject(rl, "min_interval_ms", c->relay.min_interval_ms);
    cJSON_AddBoolToObject(rl, "report_change", c->relay.report_change);
    cJSON_AddBoolToObject(rl, "active_low", c->relay.active_low);
    cJSON *g = cJSON_CreateArray();
    for (int i = 0; i < RELAY_MAX_CH; i++)
        cJSON_AddItemToArray(g, cJSON_CreateNumber(c->relay.gpios[i]));
    cJSON_AddItemToObject(rl, "gpios", g);
    cJSON *il = cJSON_CreateArray();
    for (int i = 0; i < c->relay.interlock_groups; i++) {
        cJSON *pair = cJSON_CreateArray();
        cJSON_AddItemToArray(pair, cJSON_CreateNumber(c->relay.interlock[i][0]));
        cJSON_AddItemToArray(pair, cJSON_CreateNumber(c->relay.interlock[i][1]));
        cJSON_AddItemToArray(il, pair);
    }
    cJSON_AddItemToObject(rl, "interlock", il);
    return r;
}

/** @brief 恢复默认配置并清空认证凭据；调用方随后重启设备 */
esp_err_t config_reset(void)
{
    set_defaults();
    esp_err_t e = config_save();
    if (e == ESP_OK) e = auth_reset();
    return e;
}
