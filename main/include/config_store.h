/**
 * @file    config_store.h
 * @brief   system 层：NVS 配置存储、schema 校验、部分更新与脱敏导出。
 *
 * 配置以 system_cfg_t 二进制 blob 存于 NVS 命名空间 "relay_cfg" 的 "config" 键。
 * 对外只暴露只读快照 config_get()，写入统一走 config_apply_patch()（先校验后落盘），
 * 这样热更新逻辑可以集中在 HTTP 配置端点一处。
 */

#pragma once
#include "relay_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 NVS、创建互斥锁、载入配置；无有效配置时写入默认值。
 * @note  NVS 无空闲页或版本不匹配时自动擦除后重试；必须最先于其他模块调用。
 * @return ESP_OK 或 ESP_ERR_*（内部使用 ESP_ERROR_CHECK 断言关键失败）
 */
esp_err_t config_store_init(void);

/**
 * @brief 取得全局只读配置快照。
 * @return 进程内唯一实例的指针，生命周期与固件一致，调用方不得 free/写入。
 */
const system_cfg_t *config_get(void);

/**
 * @brief 按 JSON 补丁部分更新配置（只改出现的字段），校验通过后写 NVS。
 * @param patch  配置对象，协议相关字段可放在 "protocols" 子对象下
 * @param err    校验失败时的中文原因输出缓冲区
 * @param errlen err 容量
 * @return ESP_OK / ESP_ERR_INVALID_ARG（校验失败，原因写入 err）
 * @note  采用"先复制 next、全部校验通过再整体赋值"的方式，不会出现半生效状态。
 */
esp_err_t config_apply_patch(cJSON *patch, char *err, size_t errlen);

/**
 * @brief 导出配置为 cJSON 对象，供 GET /api/config 使用（密码字段替换为 ********）。
 * @return 新对象，调用方负责 cJSON_Delete。
 */
cJSON *config_to_json(void);

/**
 * @brief 把当前内存快照写入 NVS 并 commit（内部加互斥锁）。
 * @return ESP_OK 或 NVS 错误码
 */
esp_err_t config_save(void);

/** @brief 恢复出厂配置并清空认证凭据；调用方随后负责重启。 */
esp_err_t config_reset(void);

/**
 * @brief 判断补丁中是否出现某个顶层（或 protocols 下）配置分组键。
 * @note  用于配置热更新矩阵，避免"点保存就断网重连"。
 */
bool config_has_key(cJSON *patch, const char *key);

/** @brief 仅供 auth 模块回写"首次登录必须改密"标志。 */
esp_err_t config_set_must_change_from_auth(bool v);

#ifdef __cplusplus
}
#endif
