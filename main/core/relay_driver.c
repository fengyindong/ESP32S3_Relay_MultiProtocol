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
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "relay_drv";
static relay_point_t s_points[RELAY_MAX_CH];
static uint32_t s_rev;
static nvs_handle_t s_nvs;
static bool s_dirty;
static QueueHandle_t s_save_queue;
/* GPIO 执行使用已应用的配置，避免热更新尚未出队时写到新引脚。 */
static relay_cfg_t s_applied_cfg;
static int64_t s_last_action_us[RELAY_MAX_CH];

typedef struct {
    relay_point_t points[RELAY_MAX_CH];
    uint32_t rev;
} relay_state_snapshot_t;

/** @brief 串行写入快照。等待重试期间，新快照可以覆盖失败的旧快照。 */
static void relay_save_task(void *arg)
{
    relay_state_snapshot_t snapshot;
    while (xQueueReceive(s_save_queue, &snapshot, portMAX_DELAY) == pdTRUE) {
        for (;;) {
            esp_err_t err = nvs_set_blob(s_nvs, "points", snapshot.points, sizeof(snapshot.points));
            if (err == ESP_OK) err = nvs_set_u32(s_nvs, "rev", snapshot.rev);
            if (err == ESP_OK) err = nvs_commit(s_nvs);
            if (err == ESP_OK) break;
            ESP_LOGW(TAG, "Relay state save failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(1000));
            xQueueReceive(s_save_queue, &snapshot, 0);
        }
    }
    vTaskDelete(NULL);
}

/** @brief 由 relay 任务在整批执行结束后投递一次最新快照。 */
void relay_driver_schedule_save(void)
{
    if (!s_dirty) return;
    relay_state_snapshot_t snapshot = { .rev = s_rev };
    memcpy(snapshot.points, s_points, sizeof(snapshot.points));
    xQueueOverwrite(s_save_queue, &snapshot);
    s_dirty = false;
}

/**
 * @brief 写 GPIO，成功后更新缓存、递增 rev 并标记需要保存。
 * @note  active_low 时逻辑值与物理电平相反；值未变且已写过引脚则直接返回，
 *        避免无意义写 NVS 与 rev 抖动。
 */
static esp_err_t apply_point(uint8_t ch, bool value)
{
    const relay_cfg_t *c = &s_applied_cfg;
    if (ch < 1 || ch > c->count) return ESP_ERR_INVALID_ARG;
    int i = ch - 1;
    if (s_points[i].value == value && s_points[i].physical != 0xFF) return ESP_OK;
    uint8_t physical = c->active_low ? (value ? 0 : 1) : (value ? 1 : 0);
    esp_err_t e = gpio_set_level((gpio_num_t)c->gpios[i], physical);
    if (e != ESP_OK) return e;
    s_points[i].ch = ch;
    s_points[i].value = value;
    s_points[i].physical = physical;
    s_rev++;
    s_dirty = true;
    return ESP_OK;
}

/**
 * @brief 配置 GPIO 为输出、置安全态、按 restore 策略恢复并写出初始电平。
 */
esp_err_t relay_driver_init(void)
{
    ESP_ERROR_CHECK(nvs_open("relay_state", NVS_READWRITE, &s_nvs));
    s_save_queue = xQueueCreate(1, sizeof(relay_state_snapshot_t));
    if (!s_save_queue) return ESP_ERR_NO_MEM;
    s_applied_cfg = config_get()->relay;
    memset(s_last_action_us, 0, sizeof(s_last_action_us));
    const relay_cfg_t *c = &s_applied_cfg;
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
    if (xTaskCreate(relay_save_task, "relay_save", 4096, NULL, 1, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    relay_driver_schedule_save();
    ESP_LOGI(TAG, "驱动初始化完成: %d 路", c->count);
    return ESP_OK;
}

/**
 * @brief 执行单通道动作。最小间隔只限制同一路重复切换，不等待。
 */
esp_err_t relay_driver_set(uint8_t ch, uint8_t op)
{
    const relay_cfg_t *c = &s_applied_cfg;
    if (ch < 1 || ch > c->count || op > 2) return ESP_ERR_INVALID_ARG;
    int i = ch - 1;
    bool target = (op == 2) ? !s_points[i].value : (bool)op;
    if (target == s_points[i].value && s_points[i].physical != 0xFF) return ESP_OK;
    int64_t last = s_last_action_us[i];
    int64_t interval_us = (int64_t)c->min_interval_ms * 1000;
    if (last && interval_us > 0 && esp_timer_get_time() - last < interval_us)
        return ESP_ERR_INVALID_STATE;
    /* 互锁：打开某路前，自动关闭同组的其它通道（例如正反转继电器不可同时吸合） */
    if (target) {
        for (int g = 0; g < c->interlock_groups; g++) {
            uint8_t a = c->interlock[g][0], b = c->interlock[g][1];
            uint8_t other = 0;
            if (ch == a) other = b; else if (ch == b) other = a;
            if (other && other <= c->count && s_points[other-1].value) {
                esp_err_t e = apply_point(other, false);
                if (e != ESP_OK) return e;
                s_last_action_us[other - 1] = esp_timer_get_time();
            }
        }
    }
    esp_err_t err = apply_point(ch, target);
    if (err == ESP_OK) s_last_action_us[i] = esp_timer_get_time();
    return err;
}

/** @brief 点动起始动作；结束由 proto_schedule_pulse_off 定时器安排 */
esp_err_t relay_driver_pulse(uint8_t ch, uint32_t ms)
{
    if (ms < 50 || ms > 60000) return ESP_ERR_INVALID_ARG;
    return relay_driver_set(ch, 1);
}

/** @brief 点动到期强制断开，最小间隔不延长点动时间。 */
esp_err_t relay_driver_pulse_off(uint8_t ch)
{
    if (ch < 1 || ch > s_applied_cfg.count) return ESP_ERR_INVALID_ARG;
    if (!s_points[ch - 1].value) return ESP_OK;
    esp_err_t err = apply_point(ch, false);
    if (err == ESP_OK) s_last_action_us[ch - 1] = esp_timer_get_time();
    return err;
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
    s_applied_cfg = config_get()->relay;
    memset(s_last_action_us, 0, sizeof(s_last_action_us));
    const relay_cfg_t *c = &s_applied_cfg;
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
    relay_driver_schedule_save();
    return ESP_OK;
}
