# =============================================================================
# main 组件构建脚本（ESP-IDF 约定：入口组件，app_main.c 置于组件根）
#
# 目录分层：
#   core/     协议归一化层 + 继电器驱动层（业务逻辑，不认识传输细节）
#   system/   配置 / 认证 / 网络等支撑模块
#
# 传输适配器与静态页面已按 ESP-IDF 组件规范移到工程 components/ 下：
#   components/relay_contract/   层间契约头（接口组件，被所有层 REQUIRES）
#   components/transport_*/     MQTT / WS / HTTP / TCP 四条运输管道
#   components/web_console/     页面输出 + EMBED_TXTFILES 内嵌静态页面
#
# 关键点：组件不能 REQUIRES main（会与 main 的"自动依赖全部组件"形成环），
#         因此契约头必须放在独立组件里，由 main 与各组件共同引用。
# =============================================================================

idf_component_register(
    # ---- 启动编排 ----
    SRCS
        "app_main.c"

        # ---- core：归一化层 + 执行层 ----
        "core/relay_proto.c"
        "core/relay_driver.c"

        # ---- system：支撑模块 ----
        "system/config_store.c"
        "system/auth.c"
        "system/net_manager.c"

    # main 不自带头文件：层间契约由 relay_contract 组件提供
    REQUIRES
        relay_contract
        transport_mqtt
        transport_ws
        transport_http
        transport_tcp
        web_console
        esp_http_server
        esp_netif
        esp_wifi
        esp_event
        nvs_flash
        esp_driver_gpio
        esp_hw_support
        esp_timer
        espressif__cjson
        espressif__mqtt
)
