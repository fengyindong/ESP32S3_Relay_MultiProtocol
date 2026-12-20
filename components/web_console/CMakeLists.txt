# 内嵌 Web 控制台组件：页面输出 + 编译期嵌入的静态 HTML。
# EMBED_TXTFILES 生成的符号名取自文件名（_binary_login_html_start 等），
# 与 web/ 子目录无关，因此 web_ui.c 中的 extern 声明无需改动。
idf_component_register(
    SRCS "web_ui.c"
    REQUIRES
        relay_contract
        esp_http_server
    EMBED_TXTFILES
        "web/login.html"
        "web/console.html"
)
