/**
 * @file    web_ui.h
 * @brief   system 层：发送编译期内嵌的静态页面（无文件系统依赖）。
 *
 * 页面由 components/web_console/CMakeLists.txt 的 EMBED_TXTFILES 嵌入 .rodata，
 * 链接符号为 _binary_login_html_start/_end 与 _binary_console_html_start/_end，
 * 符号名取自文件名，与 web/ 子目录无关。
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 输出内嵌 HTML 页面。
 * @param req  httpd 请求句柄
 * @param name "login" 输出登录页，其余值输出控制台页
 * @return httpd_resp_send 的结果
 * @note  统一设置 Cache-Control: no-store，避免登录后浏览器缓存旧页面。
 */
esp_err_t web_ui_send(httpd_req_t *req, const char *name);

#ifdef __cplusplus
}
#endif
