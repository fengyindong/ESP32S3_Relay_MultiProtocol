/**
 * @file    net_manager.h
 * @brief   system 层：WiFi STA / SoftAP 配网、动态与静态 IP、安全网与恢复按键。
 *
 * 三条防"配错 IP 就再也进不去控制台"的措施：
 *  - 首次启动（ssid 为空）自动开开放热点 ESP32S3-Relay-XXXX / 192.168.4.1；
 *  - 静态 IP 下启动 60 秒无人成功登录 → 自动回退 DHCP 并重配网络；
 *  - BOOT 键（GPIO0）长按 5 秒 → 恢复出厂网络与认证并重启。
 */

#pragma once
#include "relay_system.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 netif / 事件循环 / WiFi，按配置启动 STA 或 SoftAP 并等待拿到 IP。
 * @note  内部创建 BOOT 键扫描任务与 boot guard 任务。
 */
esp_err_t net_manager_init(void);

/** @brief 停止 WiFi、销毁 netif、按最新配置重新建链（会短暂断网）。 */
esp_err_t net_manager_reconfigure(void);

/** @brief 异步请求重配（延迟 1.5 秒，等当前 HTTP 响应发完再切网络）。 */
void net_manager_request_reconfigure(void);

/** @brief 取得当前 IPv4 字符串；无 netif 时返回 "0.0.0.0"。 */
void net_manager_ip(char *buf, size_t len);
esp_err_t net_manager_get_ip_info(esp_netif_ip_info_t *info);
esp_err_t net_manager_get_dns_info(esp_netif_dns_info_t *info);

/** @brief STA 模式 RSSI；AP 模式返回 0。 */
int net_manager_rssi(void);

/** @brief 是否已取得有效 IP。 */
bool net_manager_connected(void);

/** @brief 当前是否处于 SoftAP 配网模式。 */
bool net_manager_is_ap(void);

#ifdef __cplusplus
}
#endif
