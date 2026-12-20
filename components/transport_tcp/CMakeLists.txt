# TCP Client 运输管道：lwIP socket，设备主动外连服务器，按换行分帧搬运 JSON。
idf_component_register(
    SRCS "tcp_adapter.c"
    REQUIRES
        relay_contract
        lwip
        esp_timer
)
