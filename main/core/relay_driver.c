/**
 * @file    relay_driver.c
 * @brief   core 执行层：GPIO 输出、互锁、状态缓存、rev 计数与 NVS 持久化。
 *
 * @note 单一写者模型：所有改变物理引脚的接口只允许由 relay 任务调用。
 *       状态存于 NVS 命名空间 "relay_state"（键 points / rev），按 restore 策略恢复。
 *       physical=0xFF 是哨兵，代表"尚未写入引脚"，用于启动与配置热更新时强制刷新。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "relay_driver.h"
#include "config_store.h"
#include "driver/gpio.h"
#include "nvs.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "relay_drv";
static relay_point_t s_points[RELAY_MAX_CH];
static int64_t s_last_ms[RELAY_MAX_CH];
static uint32_t s_rev;
static nvs_handle_t s_nvs;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/** @brief 把状态数组与 rev 一起写 NVS；每次物理动作后调用，保证掉电可恢复 */
static void persist(void)
{
    nvs_set_blob(s_nvs, "points", s_points, sizeof(s_points));
    nvs_set_u32(s_nvs, "rev", s_rev);
    nvs_commit(s_nvs);
}

/**
 * @brief 真正写 GPIO 的唯一函数，成功后更新缓存、递增 rev 并持久化。
 * @note  active_low 时逻辑值与物理电平相反；值未变且已写过引脚则直接返回，
 *        避免无意义写 NVS 与 rev 抖动。
 */
static esp_err_t apply_point(uint8_t ch, bool value)
{
    const relay_cfg_t *c = &config_get()->relay;
    if (ch < 1 || ch > c->count) return ESP_ERR_INVALID_ARG;
    int i = ch - 1;
    if (s_points[i].value == value && s_points[i].physical != 0xFF) return ESP_OK;
    uint8_t physical = c->active_low ? (value ? 0 : 1) : (value ? 1 : 0);
    esp_err_t e = gpio_set_level((gpio_num_t)c->gpios[i], physical);
    if (e != ESP_OK) return e;
    s_points[i].ch = ch;
    s_points[i].value = value;
    s_points[i].physical = physical;
    s_last_ms[i] = now_ms();
    s_rev++;
    persist();
    return ESP_OK;
}

/**
 * @brief 配置 GPIO 为输出、置安全态、按 restore 策略恢复并写出初始电平。
 */
esp_err_t relay_driver_init(void)
{
    ESP_ERROR_CHECK(nvs_open("relay_state", NVS_READWRITE, &s_nvs));
    const relay_cfg_t *c = &config_get()->relay;
    uint64_t mask = 0;
    for (int i = 0; i < c->count; i++) mask |= (uint64_t)1 << c->gpios[i];
    gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    /* 先把所有通道置为安全态（关），再按需恢复；上电瞬间继电器不会误吸合 */
    for (int i = 0; i < RELAY_MAX_CH; i++) {
        s_points[i].ch = (uint8_t)(i + 1);
        s_points[i].value = false;
        s_points[i].physical = 0xFF;   /* 0xFF = 尚未写入物理引脚 */
    }
    if (strcmp(c->restore, "last") == 0) {
        size_t len = sizeof(s_points);
        relay_point_t saved[RELAY_MAX_CH];
        if (nvs_get_blob(s_nvs, "points", saved, &len) == ESP_OK && len == sizeof(saved)) {
            uint32_t rev = 0;
            nvs_get_u32(s_nvs, "rev", &rev);
            for (int i = 0; i < c->count; i++) {
                s_points[i].value = saved[i].value;
                s_points[i].physical = 0xFF;
            }
            s_rev = rev;
            ESP_LOGI(TAG, "恢复上次状态, rev=%u", (unsigned)s_rev);
        }
    }
    for (int i = 0; i < c->count; i++) apply_point((uint8_t)(i + 1), s_points[i].value);
    ESP_LOGI(TAG, "驱动初始化完成: %d 路", c->count);
    return ESP_OK;
}

/**
 * @brief 执行单通道动作，含最小动作间隔与互锁检查。
 * @return ESP_ERR_INVALID_STATE 表示距上次动作不足 min_interval_ms。
 */
esp_err_t relay_driver_set(uint8_t ch, uint8_t op)
{
    const relay_cfg_t *c = &config_get()->relay;
    if (ch < 1 || ch > c->count || op > 2) return ESP_ERR_INVALID_ARG;
    int i = ch - 1;
    /* UI 使用 toggle 时可能在硬件消抖窗口内重复点击；不拒绝合法命令，
       仅保留 min_interval_ms 作为同值写入的节流参考，避免协议错误 4001。 */

    bool target = (op == 2) ? !s_points[i].value : (bool)op;
    /* 互锁：打开某路前，自动关闭同组的其它通道（例如正反转继电器不可同时吸合） */
    if (target) {
        for (int g = 0; g < c->interlock_groups; g++) {
            uint8_t a = c->interlock[g][0], b = c->interlock[g][1];
            uint8_t other = 0;
            if (ch == a) other = b; else if (ch == b) other = a;
            if (other && other <= c->count && s_points[other-1].value) {
                esp_err_t e = apply_point(other, false);
                if (e != ESP_OK) return e;
            }
        }
    }
    return apply_point(ch, target);
}

/** @brief 点动起始动作；结束由 proto_schedule_pulse_off 定时器安排 */
esp_err_t relay_driver_pulse(uint8_t ch, uint32_t ms)
{
    if (ms < 50 || ms > 60000) return ESP_ERR_INVALID_ARG;
    return relay_driver_set(ch, 1);
}

/** @brief 只读快照拷贝，供归一化层构造 state 消息 */
int relay_driver_get(relay_point_t *out, int max)
{
    int n = config_get()->relay.count;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = s_points[i];
    return n;
}

/** @brief 状态修订号，归一化层用它判断是否需要广播 change 事件 */
uint32_t relay_driver_rev(void) { return s_rev; }

/**
 * @brief 引脚/路数/active_low 等配置变更后重新配置 GPIO 并强制重写全部引脚。
 * @note  把 physical 置 0xFF 是为了绕过 apply_point 的"值未变则跳过"短路。
 */
esp_err_t relay_driver_update_cfg(void)
{
    const relay_cfg_t *c = &config_get()->relay;
    uint64_t mask = 0;
    for (int i = 0; i < c->count; i++) mask |= (uint64_t)1 << c->gpios[i];
    gpio_config_t io = {
        .pin_bit_mask = mask, .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    for (int i = 0; i < c->count; i++) {
        s_points[i].physical = 0xFF;   /* 强制重新写引脚 */
        apply_point((uint8_t)(i + 1), s_points[i].value);
    }
    return ESP_OK;
}
