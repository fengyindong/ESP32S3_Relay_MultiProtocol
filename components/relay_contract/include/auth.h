/**
 * @file    auth.h
 * @brief   system 层：管理面登录认证（SHA-256 KDF + 随机 session token）。
 *
 * 密码不以明文存储：NVS 命名空间 "auth_cfg" 保存随机 salt 与 10000 轮
 * SHA-256 派生结果。会话保存在内存数组中，重启即失效。
 * 实现不依赖 mbedTLS，规避 IDF v6 MbedTLS 4 / PSA API 差异。
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 打开 NVS 命名空间；首次启动生成 salt 与默认口令 hash。 */
esp_err_t auth_init(void);

/**
 * @brief 校验账号口令并签发会话 token。
 * @param user  用户名（须与配置一致）
 * @param pass  明文口令
 * @param token 输出 64 字符 hex token
 * @param len   token 缓冲区容量，须 >= RELAY_TOKEN_BYTES*2+1
 * @return ESP_OK / ESP_ERR_TIMEOUT（临时锁定）/ ESP_ERR_NOT_FOUND（凭据错误）
 * @note  连续 5 次失败锁定 60 秒；成功登录会置位 boot guard 判定标志。
 */
esp_err_t auth_login(const char *user, const char *pass, char *token, size_t len);

/** @brief 校验 token 是否存在且未过期（供管理 API 守卫调用）。 */
bool auth_check_token(const char *token);

/** @brief 注销会话，使 token 立即失效。 */
void auth_logout(const char *token);

/**
 * @brief 修改口令：校验旧口令、更新 salt/hash、清空全部会话。
 * @return ESP_OK / ESP_ERR_INVALID_ARG（新口令 6..63 字符）/ ESP_ERR_NOT_FOUND
 */
esp_err_t auth_change_password(const char *oldp, const char *newp);

/** @brief 是否处于"首次登录必须改密"状态。 */
bool auth_must_change(void);

/** @brief 本次启动以来是否出现过成功登录（静态 IP 安全网判定依据）。 */
bool auth_had_successful_login(void);

/** @brief 手工置位成功登录标志（HTTP 登录处理器调用）。 */
void auth_note_success_login(void);

/** @brief 清空会话并擦除认证命名空间（恢复出厂时调用）。 */
esp_err_t auth_reset(void);

#ifdef __cplusplus
}
#endif
