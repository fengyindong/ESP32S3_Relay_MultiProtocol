/**
 * @file    mqtt_adapter.c
 * @brief   adapters 层 / MQTT 管道（espressif/mqtt 组件，来自 IDF 组件注册表）。
 *
 * 订阅 cmd_topic 收命令，发布到 state_topic 回状态；连上 broker 时先推一条 hello。
 * 主题、broker URI、认证与 QoS 全部来自配置，可在控制台热修改后调用
 * mqtt_adapter_restart() 重建客户端。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "adapters.h"
#include "config_store.h"
#include "relay_proto.h"
#include "mqtt_client.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "mqtt_ad";
static esp_mqtt_client_handle_t s_client;

/**
 * @brief MQTT 事件回调：连接 / 断开 / 收到消息。
 * @note  MQTT_EVENT_DATA 只负责把载荷补 NUL、解析成 cJSON 并投递；
 *        e->data 不是 NUL 结尾的，必须拷贝后使用。
 */
static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
    const mqtt_cfg_t *c = &config_get()->mqtt;
    switch (id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "已连接 broker, 订阅 %s", c->cmd_topic);
        esp_mqtt_client_subscribe(s_client, c->cmd_topic, c->qos);
#ifdef CONFIG_RELAY_MQTT_HELLO_ON_CONNECT
        {
            char *hello = proto_build_hello();
            esp_mqtt_client_publish(s_client, c->state_topic, hello, 0, c->qos, c->retain);
            free(hello);
        }
#endif
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "与 broker 断开");
        break;
    case MQTT_EVENT_DATA:
        if (!e->data || e->data_len <= 0 || e->data_len >= RELAY_MAX_JSON) break;
        {
            char *buf = malloc(e->data_len + 1);
            if (!buf) break;
            memcpy(buf, e->data, e->data_len);
            buf[e->data_len] = 0;
            cJSON *root = cJSON_Parse(buf);
            free(buf);
            if (!root) {
                ESP_LOGW(TAG, "非 JSON 消息，忽略");
                break;
            }
            cmd_envelope_t env = {0};
            env.route.src = PROTO_SRC_MQTT;
            strncpy(env.route.reply_to, c->state_topic, sizeof(env.route.reply_to) - 1);
            env.root = root;
            if (proto_submit(&env) != ESP_OK) ESP_LOGW(TAG, "命令队列满载");
        }
        break;
    default:
        break;
    }
}

/**
 * @brief 发送回调：优先用 route->reply_to，为空时回落到配置的 state_topic。
 */
void mqtt_adapter_send(const reply_route_t *route, const char *json, size_t len, void *user)
{
    if (!s_client) return;
    const mqtt_cfg_t *c = &config_get()->mqtt;
    const char *topic = route->reply_to[0] ? route->reply_to : c->state_topic;
    esp_mqtt_client_publish(s_client, topic, json, (int)len, c->qos, c->retain);
}

static void mqtt_adapter_broadcast(const char *json)
{
    if (!s_client || !config_get()->mqtt.enabled) return;
    const mqtt_cfg_t *c = &config_get()->mqtt;
    esp_mqtt_client_publish(s_client, c->state_topic, json, 0, c->qos, c->retain);
}

/**
 * @brief 按配置初始化并启动 MQTT 客户端，注册发送回调。
 * @note  v6.1 的 esp_mqtt_client_config_t 使用嵌套字段
 *        broker.address.uri / credentials.authentication.password。
 */
esp_err_t mqtt_adapter_start(void)
{
    const mqtt_cfg_t *c = &config_get()->mqtt;
    if (!c->enabled) { ESP_LOGI(TAG, "MQTT 未启用"); return ESP_OK; }
    esp_mqtt_client_config_t cfg = {0};
    cfg.broker.address.uri = c->uri;
    cfg.credentials.username = c->user;
    cfg.credentials.authentication.password = c->password;
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_client));
    proto_register_sender(PROTO_SRC_MQTT, mqtt_adapter_send, NULL);
    proto_register_broadcast(PROTO_SRC_MQTT, mqtt_adapter_broadcast);
    ESP_LOGI(TAG, "MQTT 适配器启动: %s", c->uri);
    return ESP_OK;
}

/** @brief 配置热更新：停止并销毁旧客户端后按新配置重启 */
esp_err_t mqtt_adapter_restart(void)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    return mqtt_adapter_start();
}
