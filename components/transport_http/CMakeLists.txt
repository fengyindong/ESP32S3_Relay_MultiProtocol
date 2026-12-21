# HTTP 运输管道：管理 REST API + 统一协议命令入口 + SSE 上报。
# web_console 提供页面输出、transport_mqtt/tcp 提供配置热更新入口，
# 这些符号最终由 IDF 的 --start-group 链接组统一解析。
idf_component_register(
    SRCS "http_adapter.c"
    REQUIRES
        relay_contract
        esp_http_server
        esp_wifi
        esp_netif
        lwip
        esp_timer
        esp_system
        web_console
        transport_mqtt
        transport_tcp
)
