# WebSocket 运输管道：复用 httpd 内建 WS 支持，不引外部 WS 组件。
idf_component_register(
    SRCS "ws_adapter.c"
    REQUIRES
        relay_contract
        esp_http_server
)
