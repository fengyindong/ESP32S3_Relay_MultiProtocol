# 接口组件：只提供层间契约头（include/），无 .c 源文件。
# IDF 会把它生成为 INTERFACE 库；REQUIRES 中的 include 路径会传递给所有依赖者。
idf_component_register(
    INCLUDE_DIRS "include"
    REQUIRES
        esp_http_server
        espressif__cjson
)
