/**
 * @file    app_main.c
 * @brief   启动编排：按依赖顺序初始化各层，然后交出控制权给 FreeRTOS 调度器。
 *
 * 顺序不可随意调整：
 *   配置 → 认证 → 驱动 → 网络 → 归一化层 → HTTP → WS → MQTT → TCP Client
 *   - 驱动/网络都要读配置；归一化层要先建队列，适配器才能注册发送回调；
 *   - WS 服务端复用 httpd 实例，必须在 http_adapter_start() 之后启动；
 *   - MQTT 连上后会发布 hello，放到最后可确保发送回调已注册完毕。
 * 本函数返回后，实际工作全部由各模块创建的任务承担。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "config_store.h"
#include "auth.h"
#include "relay_driver.h"
#include "net_manager.h"
#include "relay_proto.h"
#include "adapters.h"
#include "sdkconfig.h"
#include "esp_log.h"

static const char *TAG = "app";

/**
 * @brief 固件入口，完成一次性初始化并广播 boot 事件。
 * @note  任一步骤失败都会由 ESP_ERROR_CHECK 中止并打印，便于串口定位。
 */
void app_main(void)
{
    ESP_LOGI(TAG, "===== ESP32-S3 多协议继电器控制系统  fw=%s  proto=v%d =====",
             RELAY_FW_VER, RELAY_PROTO_VER);

    ESP_ERROR_CHECK(config_store_init());
    ESP_ERROR_CHECK(auth_init());
    ESP_ERROR_CHECK(relay_driver_init());
    ESP_ERROR_CHECK(net_manager_init());
    ESP_ERROR_CHECK(proto_core_init());
    ESP_ERROR_CHECK(http_adapter_start());
    ESP_ERROR_CHECK(ws_adapter_start(http_adapter_server_handle()));
    ESP_ERROR_CHECK(mqtt_adapter_start());
    ESP_ERROR_CHECK(tcp_adapter_start());

#ifdef CONFIG_RELAY_APP_BOOT_BROADCAST
    proto_broadcast_event(PROTO_EV_BOOT, "boot", NULL, 0);
#endif

    char ip[16];
    net_manager_ip(ip, sizeof(ip));
    ESP_LOGI(TAG, "就绪: http://%s/   dev=%s   cmd=%s   ws=%s",
             ip, proto_dev_id(), config_get()->http.cmd_path, config_get()->ws.path);
    if (net_manager_is_ap())
        ESP_LOGW(TAG, "当前为 AP 配网模式，请在控制台填写 WiFi 后保存，设备将切换为 STA");
}
