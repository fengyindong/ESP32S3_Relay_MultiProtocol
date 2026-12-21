/**
 * @file    net_manager.c
 * @brief   system 层：WiFi STA / SoftAP 配网、动态与静态 IP、安全网与恢复按键。
 *
 * 三条防"IP 配错就永远进不了控制台"的兜底：
 *   1) ssid 为空 → 开放热点 ESP32S3-Relay-XXXX / 192.168.4.1，控制台填完 WiFi 自动切 STA；
 *   2) 静态 IP 且启动 60 秒无人成功登录 → 回退 DHCP 并重配网络；
 *   3) BOOT 键（GPIO0）长按 5 秒 → 恢复出厂网络与认证并重启。
 * @note  netif 在 STA/AP 切换时销毁重建，s_netif 始终指向当前生效实例。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "net_manager.h"
#include "config_store.h"
#include "auth.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "net";
static esp_netif_t *s_netif;
static bool s_ap;

/**
 * @brief 只告警不中止地执行一个 ESP-IDF 调用。
 * @note  IDF 没有 ESP_ERROR_CHECK_WARN 宏；网络配置属于可降级路径
 *        （例如 DHCP client 尚未启动时 stop 会返回错误），失败不应 abort 整机。
 */
#define NET_TRY(expr, what) do {                                              \
    esp_err_t _e = (expr);                                                    \
    if (_e != ESP_OK) {                                                       \
        ESP_LOGW(TAG, "%s failed: %s", (what), esp_err_to_name(_e));          \
    }                                                                         \
} while (0)

static void boot_key_task(void *arg);
static void boot_guard_task(void *arg);
static void offline_guard_task(void *arg);
static void reconfigure_task(void *arg);

/**
 * @brief WiFi/IP 事件回调：STA 断开时自动重连，AP 有客户端接入时打日志。
 */
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED && !s_ap) {
        ESP_LOGW(TAG, "WiFi 断开，重连中");
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "有客户端接入 AP 配网热点");
    }
}

/**
 * @brief 按配置应用 DHCP 或静态 IP（含网关、掩码与主 DNS）。
 * @note  静态模式必须先 stop dhcpc 再 set_ip_info，否则 DHCP 会覆盖设置。
 */
static void apply_ip_mode(void)
{
    const ip_cfg_t *ip = &config_get()->ip;
    if (ip->mode == IP_MODE_STATIC) {
        NET_TRY(esp_netif_dhcpc_stop(s_netif), "dhcpc_stop");
        esp_netif_ip_info_t info = {0};
        esp_netif_str_to_ip4(ip->addr, &info.ip);
        esp_netif_str_to_ip4(ip->gw,   &info.gw);
        esp_netif_str_to_ip4(ip->mask, &info.netmask);
        NET_TRY(esp_netif_set_ip_info(s_netif, &info), "set_ip_info");
        esp_netif_dns_info_t dns = {0};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        esp_netif_str_to_ip4(ip->dns, &dns.ip.u_addr.ip4);
        NET_TRY(esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns), "set_dns");
        ESP_LOGI(TAG, "静态 IP: %s", ip->addr);
    } else {
        NET_TRY(esp_netif_dhcpc_start(s_netif), "dhcpc_start");
        ESP_LOGI(TAG, "DHCP 模式");
    }
}

/** @brief 最多等 18 秒拿到非零 IP，供启动日志与后续适配器打印访问地址 */
static void wait_ip(void)
{
    esp_netif_ip_info_t info = {0};
    for (int i = 0; i < 60; i++) {
        if (esp_netif_get_ip_info(s_netif, &info) == ESP_OK && info.ip.addr != 0) {
            char b[16]; net_manager_ip(b, sizeof(b));
            ESP_LOGI(TAG, "已获取 IP: %s", b);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    ESP_LOGW(TAG, "等待 IP 超时");
}

/**
 * @brief 开启开放 SoftAP 配网热点，SSID 带 MAC 后两字节避免重名。
 * @note  控制台固定可通过 http://192.168.4.1 访问。
 */
static void start_ap(void)
{
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char ssid[33];
    snprintf(ssid, sizeof(ssid), "ESP32S3-Relay-%02X%02X", mac[4], mac[5]);
    s_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    wifi_config_t cfg = {0};
    strncpy((char *)cfg.ap.ssid, ssid, sizeof(cfg.ap.ssid) - 1);
    cfg.ap.ssid_len = (uint8_t)strlen(ssid);
    cfg.ap.channel = 1;
    cfg.ap.max_connection = 4;
    cfg.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGW(TAG, "首次配网模式: 连接热点 %s, 浏览器打开 http://192.168.4.1", ssid);
}

/** @brief 建立 STA netif、设置主机名与凭据、应用 IP 模式并发起连接 */
static void start_sta(void)
{
    const wifi_cfg_t *w = &config_get()->wifi;
    s_netif = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_netif, w->hostname));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid, w->ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, w->password, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    apply_ip_mode();
    NET_TRY(esp_wifi_set_ps(WIFI_PS_NONE), "wifi_set_ps");
    ESP_ERROR_CHECK(esp_wifi_connect());
    ESP_LOGI(TAG, "连接 WiFi: %s", w->ssid);
}

/**
 * @brief 初始化 netif/事件循环/WiFi，按配置启动 STA 或 AP，并拉起两个守护任务。
 */
esp_err_t net_manager_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&ic));
    s_ap = (config_get()->wifi.ssid[0] == 0);
    if (s_ap) start_ap(); else start_sta();
    wait_ip();

    /* BOOT 键（GPIO0）长按 5 秒恢复出厂网络与认证配置；输入上拉，按下为低 */
    gpio_config_t boot = {
        .pin_bit_mask = 1ULL << 0, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&boot);
    xTaskCreate(boot_key_task, "bootkey", 2048, NULL, 2, NULL);
    xTaskCreate(boot_guard_task, "bootguard", 2048, NULL, 2, NULL);
    xTaskCreate(offline_guard_task, "offguard", 2048, NULL, 2, NULL);
    return ESP_OK;
}

/** @brief 每 100ms 采一次 BOOT 键，连续 50 次低电平（约 5 秒）触发恢复出厂 */
static void boot_key_task(void *arg)
{
    int low = 0;
    while (1) {
        if (gpio_get_level(GPIO_NUM_0) == 0) {
            if (++low >= 50) {
                ESP_LOGW(TAG, "BOOT 键长按 5 秒，恢复出厂配置并重启");
                config_reset();
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
        } else low = 0;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/**
 * @brief 静态 IP 安全网：启动 60 秒仍无成功登录则改为 DHCP 并重配。
 * @note  依据 auth_had_successful_login()；成功后自行删除任务。
 */
static void boot_guard_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(RELAY_BOOT_GUARD_MS));
    if (!auth_had_successful_login() && config_get()->ip.mode == IP_MODE_STATIC) {
        ESP_LOGW(TAG, "启动后 60 秒无人登录，静态 IP 可能配错，回退 DHCP");
        cJSON *patch = cJSON_Parse("{\"ip\":{\"mode\":\"dhcp\"}}");
        char err[128] = {0};
        if (patch) { config_apply_patch(patch, err, sizeof(err)); cJSON_Delete(patch); }
        net_manager_reconfigure();
    }
    vTaskDelete(NULL);
}

/**
 * @brief 断网自动重启守护：连续离线超过 offline_reboot_min 分钟则重启设备。
 * @note  AP 配网模式不算"断网"（此时本来就没有上游网络），避免反复重启；
 *        阈值取配置快照，控制台设为 0 即关闭该功能。
 */
static void offline_guard_task(void *arg)
{
    int offline_s = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        int limit_min = config_get()->offline_reboot_min;
        if (limit_min <= 0 || s_ap) { offline_s = 0; continue; }
        offline_s = net_manager_connected() ? 0 : offline_s + 10;
        if (offline_s >= limit_min * 60) {
            ESP_LOGW(TAG, "已断网 %d 分钟，执行自动重启", limit_min);
            esp_restart();
        }
    }
}

/** @brief 延迟 1.5 秒再重配网络，避免切断正在返回的 HTTP 响应 */
static void reconfigure_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));   /* 等当前 HTTP 响应发完 */
    net_manager_reconfigure();
    vTaskDelete(NULL);
}

/** @brief 供配置端点调用的异步重配入口（不阻塞当前请求） */
void net_manager_request_reconfigure(void)
{
    xTaskCreate(reconfigure_task, "netreconf", 4096, NULL, 4, NULL);
}

/**
 * @brief 停止 WiFi、销毁 netif 并按最新配置重新建链。
 * @note  控制台保存 WiFi/IP 后由 reconfigure_task 间接触发，不在 httpd 上下文直接执行。
 */
esp_err_t net_manager_reconfigure(void)
{
    bool want_ap = (config_get()->wifi.ssid[0] == 0);
    NET_TRY(esp_wifi_stop(), "wifi_stop");
    if (s_netif) { esp_netif_destroy(s_netif); s_netif = NULL; }
    s_ap = want_ap;
    if (s_ap) start_ap();
    else { start_sta(); }
    wait_ip();
    char b[16]; net_manager_ip(b, sizeof(b));
    ESP_LOGI(TAG, "网络重配完成: %s", b);
    return ESP_OK;
}

/** @brief 输出当前 IPv4 字符串，供状态 API、日志与配置保存回显使用 */
void net_manager_ip(char *buf, size_t len)
{
    if (!s_netif) { snprintf(buf, len, "0.0.0.0"); return; }
    esp_netif_ip_info_t info = {0};
    esp_netif_get_ip_info(s_netif, &info);
    snprintf(buf, len, IPSTR, IP2STR(&info.ip));
}

esp_err_t net_manager_get_ip_info(esp_netif_ip_info_t *info)
{
    if (!s_netif || !info) return ESP_ERR_INVALID_STATE;
    return esp_netif_get_ip_info(s_netif, info);
}

esp_err_t net_manager_get_dns_info(esp_netif_dns_info_t *info)
{
    if (!s_netif || !info) return ESP_ERR_INVALID_STATE;
    return esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, info);
}

/** @brief 读取 STA 关联 AP 的 RSSI；AP 模式或读取失败返回 0 */
int net_manager_rssi(void)
{
    if (s_ap) return 0;
    wifi_ap_record_t ap = {0};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

/** @brief 以"是否拿到非零 IP"作为联网判定 */
bool net_manager_connected(void)
{
    if (!s_netif) return false;
    esp_netif_ip_info_t info = {0};
    return esp_netif_get_ip_info(s_netif, &info) == ESP_OK && info.ip.addr != 0;
}

/** @brief 当前是否处于 SoftAP 配网模式 */
bool net_manager_is_ap(void) { return s_ap; }
