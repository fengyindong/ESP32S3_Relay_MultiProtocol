# MQTT 运输管道：espressif/mqtt（组件注册表），只搬运 JSON。
idf_component_register(
    SRCS "mqtt_adapter.c"
    REQUIRES
        relay_contract
        espressif__mqtt
)
