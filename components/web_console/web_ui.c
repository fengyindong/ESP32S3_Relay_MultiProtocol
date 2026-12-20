/**
 * @file    web_ui.c
 * @brief   system 层：把编译期内嵌的静态页面原样写出到 httpd 响应。
 *
 * 页面由本组件 CMakeLists.txt 的 EMBED_TXTFILES 放入 .rodata，无需 LittleFS/SPIFFS。
 * 链接符号由文件名生成（_binary_login_html_start/_end），因此 web/ 目录层级不影响这里。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "web_ui.h"
#include "sdkconfig.h"
#include <string.h>

/* 由构建系统生成的二进制段起止符号（在链接脚本中定义，非 C 变量） */
extern const uint8_t _binary_login_html_start[];
extern const uint8_t _binary_login_html_end[];
extern const uint8_t _binary_console_html_start[];
extern const uint8_t _binary_console_html_end[];

/**
 * @brief 选择页面并以 text/html; charset=utf-8 输出。
 * @note  设置 no-store 避免改密/登录后浏览器继续展示缓存的旧控制台。
 */
esp_err_t web_ui_send(httpd_req_t *req, const char *name)
{
    const uint8_t *start, *end;
    if (strcmp(name, "login") == 0) {
        start = _binary_login_html_start;
        end   = _binary_login_html_end;
    } else {
        start = _binary_console_html_start;
        end   = _binary_console_html_end;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", CONFIG_RELAY_WEB_CACHE_CONTROL);
    return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));
}
