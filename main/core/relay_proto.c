/**
 * @file    relay_proto.c
 * @brief   core 归一化层：统一 JSON 协议 v2 的唯一实现。
 *
 * 职责：校验 cmd → 调用 relay_driver → 生成 ack/state/error/hello JSON → 按 reply_route 回投。
 * 本文件 **不 include 任何 mqtt / websocket / httpd 头文件**，发送能力由适配器
 * 通过 proto_register_sender() / proto_register_broadcast() 反向注入。
 *
 * @section thread 线程模型
 * - 唯一的 relay 任务从 s_queue 取信封，是 GPIO 状态与 rev 的单一写者；
 * - 适配器任务只投递信封、只调用发送回调，绝不直接调用 relay_driver 的写接口；
 * - HTTP 走 proto_submit_sync() 等待结果，但执行仍发生在同一个 relay 任务里。
 *
 * @section memory 所有权
 * cmd_envelope_t.root 在入队成功后归 relay 任务所有；所有 make_xxx / build_xxx
 * 系列函数返回的字符串由调用方 free；同步结果容器放在堆上，防止超时后悬空。
 */
/* 层间契约：只引入本模块依赖的头文件 */
#include "relay_system.h"
#include "relay_proto.h"
#include "relay_driver.h"
#include "config_store.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static const char *TAG = "proto";

/** 幂等缓存条目：命令 id → 上次应答 JSON，环形覆盖，避免重传造成继电器误动作 */
typedef struct { char id[RELAY_CMD_ID_LEN]; char *json; } idem_t;
typedef struct { proto_send_cb cb; void *user; } sender_t;

/* 下标 0 保留，1..4 对应 PROTO_SRC_*（含新增的 TCP Client） */
static sender_t s_senders[5];
static proto_broadcast_cb s_bcast[6];
static int s_bcast_n;
static idem_t s_idem[RELAY_IDEM_CACHE];
static int s_idem_pos;
static QueueHandle_t s_queue;
static uint32_t s_seq;
static char s_dev[RELAY_DEV_ID_LEN];

/** @brief 单调毫秒时钟，用于 ttl 过期判定与时间戳生成 */
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static uint32_t next_seq(void) { return ++s_seq; }
static char *dump(cJSON *o) { return cJSON_PrintUnformatted(o); }

/**
 * @brief 构造所有上行消息共有的信封：v / type / dev / ts / seq。
 * @param type cmd 之外的上行类型：ack / state / error / hello
 * @note  seq 单调递增，前端发现跳号即主动拉取 snapshot 完成状态自愈。
 */
static cJSON *base(const char *type)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "v", RELAY_PROTO_VER);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "dev", s_dev);
    cJSON_AddNumberToObject(o, "ts", (double)now_ms());
    cJSON_AddNumberToObject(o, "seq", next_seq());
    return o;
}

static const char *event_name(proto_event_t ev)
{
    switch (ev) {
        case PROTO_EV_CHANGE:   return "change";
        case PROTO_EV_BOOT:     return "boot";
        case PROTO_EV_PERIODIC: return "periodic";
        case PROTO_EV_SNAPSHOT: return "snapshot";
        default:                return "exec";
    }
}

/**
 * @brief 错误码 → 英文短描述（与 README 第 3 节错误码表一一对应）。
 * @note  分类：1xxx 格式 / 2xxx 通道 / 3xxx 认证 / 4xxx 执行 / 5xxx 内部。
 */
static const char *err_msg(int code)
{
    switch (code) {
        case 1001: return "invalid json";
        case 1002: return "unsupported protocol version";
        case 1003: return "unknown type or action";
        case 1004: return "missing required field";
        case 1005: return "invalid field type or value";
        case 1006: return "payload too large";
        case 2001: return "channel out of range";
        case 2002: return "interlock rejected";
        case 2003: return "invalid value";
        case 2004: return "empty or duplicate targets";
        case 2005: return "device id mismatch";
        case 3001: return "unauthorized";
        case 3002: return "invalid signature";
        case 3003: return "forbidden";
        case 4001: return "gpio execution failed";
        case 4002: return "nvs write failed";
        case 4003: return "command expired";
        case 4004: return "queue full or device busy";
        case 5001: return "internal error";
        default:   return "internal error";
    }
}

/** @brief 构造 type=error 消息；hint 给出可操作的修复建议，供控制台直接展示 */
static char *make_error(int code, const char *ref, const char *hint)
{
    cJSON *o = base("error");
    if (ref) cJSON_AddStringToObject(o, "ref", ref);
    else cJSON_AddNullToObject(o, "ref");
    cJSON_AddNumberToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", err_msg(code));
    if (hint) cJSON_AddStringToObject(o, "hint", hint);
    return dump(o);
}

/** @brief 构造 type=ack 两阶段确认中的 accepted 阶段（ack_mode=both 时发送） */
static char *make_ack(const char *ref, const char *phase)
{
    cJSON *o = base("ack");
    cJSON_AddStringToObject(o, "ref", ref);
    cJSON_AddStringToObject(o, "phase", phase);
    cJSON_AddNumberToObject(o, "code", 0);
    return dump(o);
}

/**
 * @brief 构造 type=state 消息，命令应答与主动上报共用同一格式。
 * @param ev     事件类型，写入 event 字段
 * @param ref    关联的命令 id；主动上报为 NULL（序列化为 null）
 * @param result ok / partial / error
 * @param failed 批量执行时失败通道明细数组，所有权转入本对象
 * @note  physical 为 0xFF 时对外输出 0，表示尚未写入物理引脚。
 */
static char *make_state(proto_event_t ev, const char *ref, const char *cause,
                        const char *result, relay_point_t *pts, int n,
                        cJSON *failed, bool ack_suppressed)
{
    cJSON *o = base("state");
    if (ref) cJSON_AddStringToObject(o, "ref", ref);
    else cJSON_AddNullToObject(o, "ref");
    cJSON_AddStringToObject(o, "event", event_name(ev));
    cJSON_AddNumberToObject(o, "rev", relay_driver_rev());
    cJSON_AddStringToObject(o, "result", result);
    cJSON_AddStringToObject(o, "cause", cause ? cause : "unknown");
    cJSON *arr = cJSON_AddArrayToObject(o, "channels");
    for (int i = 0; i < n; i++) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "ch", pts[i].ch);
        cJSON_AddStringToObject(p, "value", pts[i].value ? "on" : "off");
        cJSON_AddNumberToObject(p, "physical", pts[i].physical == 0xFF ? 0 : pts[i].physical);
        cJSON_AddItemToArray(arr, p);
    }
    cJSON_AddItemToObject(o, "failed", failed ? failed : cJSON_CreateArray());
    if (ack_suppressed) cJSON_AddBoolToObject(o, "ack_suppressed", true);
    return dump(o);
}

/**
 * @brief 按应答路由查发送回调注册表并发出一条上行 JSON。
 * @note  src 直接作为数组下标；未注册回调的通道静默丢弃，不影响主流程。
 */
static void deliver(const reply_route_t *route, const char *json)
{
    int i = (int)route->src;
    if (i >= 1 && i <= 4 && s_senders[i].cb)
        s_senders[i].cb(route, json, strlen(json), s_senders[i].user);
}

/** @brief 向所有已注册的广播回调（WS 客户端 / SSE 队列）投递同一条 JSON */
static void broadcast_all(const char *json)
{
    for (int i = 0; i < s_bcast_n; i++) if (s_bcast[i]) s_bcast[i](json);
}

/* always_broadcast：把命令结果额外发布到 MQTT state_topic */
/**
 * @brief 可选旁路：把命令结果额外发布到 MQTT state_topic。
 * @note  使其他订阅者（如 Home Assistant）也能看到 HTTP/WS 发起的命令结果；
 *        由配置 always_broadcast 控制，且仅在 MQTT 已启用并注册回调时生效。
 */
static void mqtt_side_broadcast(const char *json)
{
    const system_cfg_t *c = config_get();
    if (!c->mqtt.enabled || !c->mqtt.always_broadcast || !s_senders[PROTO_SRC_MQTT].cb) return;
    reply_route_t r = { .src = PROTO_SRC_MQTT };
    strncpy(r.reply_to, c->mqtt.state_topic, sizeof(r.reply_to) - 1);
    deliver(&r, json);
}

/* 最终结果回投：原通道 + 可选 MQTT 广播；HTTP 走同步等待，不回投 */
/**
 * @brief 最终结果回投：原通道 + 可选 MQTT 广播。
 * @note  HTTP 走同步响应体，不做回投；原通道已是 MQTT 时不再重复广播。
 */
static void deliver_result(const reply_route_t *route, const char *json)
{
    if (route->src != PROTO_SRC_HTTP) deliver(route, json);
    if (route->src != PROTO_SRC_MQTT) mqtt_side_broadcast(json);
}

/** @brief 命中幂等缓存时返回应答副本，调用方 free */
static char *idem_find(const char *id)
{
    for (int i = 0; i < RELAY_IDEM_CACHE; i++)
        if (s_idem[i].json && strcmp(s_idem[i].id, id) == 0) return strdup(s_idem[i].json);
    return NULL;
}
/** @brief 环形写入幂等结果；旧条目释放后覆盖 */
static void idem_put(const char *id, const char *json)
{
    int i = s_idem_pos++ % RELAY_IDEM_CACHE;
    free(s_idem[i].json);
    strncpy(s_idem[i].id, id, sizeof(s_idem[i].id) - 1);
    s_idem[i].id[sizeof(s_idem[i].id) - 1] = 0;
    s_idem[i].json = strdup(json);
}

/** @brief 逻辑值 on/off/toggle → 驱动层 op 1/0/2，非法返回 -1 */
static int parse_op(const char *v)
{
    if (!v) return -1;
    if (!strcmp(v, "on")) return 1;
    if (!strcmp(v, "off")) return 0;
    if (!strcmp(v, "toggle")) return 2;
    return -1;
}

/* 收集指定通道的当前状态；chs=NULL 表示全部 */
/**
 * @brief 从驱动层状态缓存中挑出指定通道；chs=NULL 表示取全部。
 * @return 实际写出个数
 */
static int collect_points(const uint8_t *chs, int n, relay_point_t *out)
{
    relay_point_t all[RELAY_MAX_CH];
    int total = relay_driver_get(all, RELAY_MAX_CH);
    if (!chs) { memcpy(out, all, total * sizeof(relay_point_t)); return total; }
    int k = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < total; j++)
            if (all[j].ch == chs[i]) out[k++] = all[j];
    return k;
}

/**
 * @brief 校验并执行一条命令，返回待回投的 ack/state/error JSON。
 *
 * 校验顺序：信封(v/type/id/dev/ttl) → 幂等命中 → ack_mode 预处理 →
 *           targets 逐项校验 → 批量执行 → 部分失败汇总。
 * 支持 action：set / get / pulse / ping。
 * @note  本函数只在 relay 任务上下文中调用，可安全地连续写 GPIO。
 */
static char *handle_cmd(cmd_envelope_t *env)
{
    cJSON *r = env->root;
    if (!r) return make_error(1001, NULL, "body must be a JSON object");

    cJSON *jv = cJSON_GetObjectItemCaseSensitive(r, "v");
    if (!cJSON_IsNumber(jv) || jv->valueint != RELAY_PROTO_VER)
        return make_error(1002, NULL, "v must equal 2");
    cJSON *jt = cJSON_GetObjectItemCaseSensitive(r, "type");
    if (!cJSON_IsString(jt) || strcmp(jt->valuestring, "cmd") != 0)
        return make_error(1003, NULL, "type must be cmd for downlink");
    cJSON *jid = cJSON_GetObjectItemCaseSensitive(r, "id");
    if (!cJSON_IsString(jid) || !jid->valuestring[0])
        return make_error(1004, NULL, "id is required");
    if (strlen(jid->valuestring) >= RELAY_CMD_ID_LEN)
        return make_error(1005, jid->valuestring, "id too long (max 31)");
    const char *id = jid->valuestring;

    cJSON *jdev = cJSON_GetObjectItemCaseSensitive(r, "dev");
    if (cJSON_IsString(jdev) && strcmp(jdev->valuestring, s_dev) != 0)
        return make_error(2005, id, "command is for another device");
    cJSON *jttl = cJSON_GetObjectItemCaseSensitive(r, "ttl");
    if (cJSON_IsNumber(jttl) && jttl->valuedouble > 0 &&
        env->received_ms + (int64_t)jttl->valuedouble < now_ms())
        return make_error(4003, id, "reduce latency or increase ttl");
    cJSON *jact = cJSON_GetObjectItemCaseSensitive(r, "action");
    if (!cJSON_IsString(jact)) return make_error(1004, id, "action is required");
    const char *act = jact->valuestring;

    /* 幂等：重复 ID 直接返回上次结果，避免 MQTT 重传导致二次动作 */
    char *cached = idem_find(id);
    if (cached) return cached;

    cJSON *jam = cJSON_GetObjectItemCaseSensitive(r, "ack_mode");
    bool both = cJSON_IsString(jam) && strcmp(jam->valuestring, "both") == 0;
    bool http_downgrade = both && env->route.src == PROTO_SRC_HTTP;
    if (both && !http_downgrade) {
        char *a = make_ack(id, "accepted");
        deliver(&env->route, a);
        free(a);
    }

    cJSON *targets = cJSON_GetObjectItemCaseSensitive(r, "targets");
    int ntarget = cJSON_IsArray(targets) ? cJSON_GetArraySize(targets) : 0;
    char cause[48];
    snprintf(cause, sizeof(cause), "cmd:%s", id);

    /* ---------------- ping ---------------- */
    if (!strcmp(act, "ping")) {
        char *s = make_state(PROTO_EV_EXEC, id, "ping", "ok", NULL, 0, NULL, http_downgrade);
        return s;
    }

    /* ---------------- set / pulse ----------------
     * 先整批校验再整批执行：任一 target 非法直接返回错误，不会出现"执行了一半才发现参数错"
     * ------------------------------------------------ */
    if (!strcmp(act, "set") || !strcmp(act, "pulse")) {
        bool is_pulse = !strcmp(act, "pulse");
        if (ntarget <= 0) return make_error(1004, id, "targets array is required for set/pulse");
        uint8_t chs[RELAY_MAX_CH], ops[RELAY_MAX_CH];
        uint32_t ms[RELAY_MAX_CH] = {0};
        int n = 0;
        cJSON *e = NULL;
        cJSON_ArrayForEach(e, targets) {
            if (n >= RELAY_MAX_CH) return make_error(1005, id, "too many targets");
            if (!cJSON_IsObject(e)) return make_error(1005, id, "each target must be an object");
            cJSON *jc = cJSON_GetObjectItemCaseSensitive(e, "ch");
            if (!cJSON_IsNumber(jc) || jc->valueint < 1 || jc->valueint > config_get()->relay.count)
                return make_error(2001, id, "valid channel range is 1..count");
            cJSON *jv = cJSON_GetObjectItemCaseSensitive(e, "value");
            int op = is_pulse ? 1 : parse_op(cJSON_IsString(jv) ? jv->valuestring : NULL);
            if (!is_pulse && op < 0) return make_error(2003, id, "value must be on/off/toggle");
            cJSON *jm = cJSON_GetObjectItemCaseSensitive(e, "ms");
            ms[n] = cJSON_IsNumber(jm) ? (uint32_t)jm->valueint : 500;
            chs[n] = (uint8_t)jc->valueint;
            ops[n] = (uint8_t)op;
            n++;
        }
        cJSON *failed = cJSON_CreateArray();
        int ok = 0;
        for (int i = 0; i < n; i++) {
            esp_err_t err = relay_driver_set(chs[i], ops[i]);
            if (err == ESP_OK) {
                ok++;
                if (is_pulse) proto_schedule_pulse_off(chs[i], ms[i]);
            } else {
                cJSON *f = cJSON_CreateObject();
                cJSON_AddNumberToObject(f, "ch", chs[i]);
                cJSON_AddNumberToObject(f, "code", err == ESP_ERR_INVALID_STATE ? 4004 : 4001);
                cJSON_AddStringToObject(f, "message", err == ESP_ERR_INVALID_STATE ?
                                        "min interval not elapsed" : err_msg(4001));
                cJSON_AddItemToArray(failed, f);
            }
        }
        if (ok == 0) {
            cJSON_Delete(failed);
            return make_error(4001, id, "no target could be executed");
        }
        relay_point_t pts[RELAY_MAX_CH];
        int np = collect_points(chs, n, pts);
        return make_state(PROTO_EV_EXEC, id, is_pulse ? "pulse" : cause,
                          cJSON_GetArraySize(failed) ? "partial" : "ok",
                          pts, np, failed, http_downgrade);
    }

    /* ---------------- get ---------------- */
    if (!strcmp(act, "get")) {
        uint8_t chs[RELAY_MAX_CH];
        int n = 0;
        cJSON *e = NULL;
        cJSON_ArrayForEach(e, targets) {
            cJSON *jc = cJSON_GetObjectItemCaseSensitive(e, "ch");
            if (!cJSON_IsNumber(jc) || jc->valueint < 1 || jc->valueint > config_get()->relay.count)
                return make_error(2001, id, "valid channel range is 1..count");
            if (n < RELAY_MAX_CH) chs[n++] = (uint8_t)jc->valueint;
        }
        relay_point_t pts[RELAY_MAX_CH];
        int np = collect_points(n ? chs : NULL, n, pts);
        return make_state(n ? PROTO_EV_EXEC : PROTO_EV_SNAPSHOT, id, "get", "ok",
                          pts, np, NULL, http_downgrade);
    }

    return make_error(1003, id, "action must be set/get/pulse/ping");
}

/**
 * @brief relay 任务：唯一的命令执行者（单一写者模型）。
 *
 * 每轮：取出信封 → 记录 rev0 → handle_cmd → 幂等缓存 → 回投/同步返回 → 释放 root
 *      → 若 rev 变化则广播 change 事件。
 * @note  同步信封的结果容器在堆上；超时后故意不释放，因本任务稍后仍会写入。
 */
static void relay_task(void *arg)
{
    cmd_envelope_t env;
    while (xQueueReceive(s_queue, &env, portMAX_DELAY) == pdTRUE) {
        uint32_t rev0 = relay_driver_rev();
        char *out = handle_cmd(&env);
        if (!out) out = make_error(5001, NULL, NULL);
        if (env.root && env.route.src != PROTO_SRC_HTTP) idem_put(
            cJSON_GetObjectItemCaseSensitive(env.root, "id") &&
            cJSON_IsString(cJSON_GetObjectItemCaseSensitive(env.root, "id"))
                ? cJSON_GetObjectItemCaseSensitive(env.root, "id")->valuestring : "unknown", out);

        if (env.sync) {
            mqtt_side_broadcast(out);   /* HTTP 命令结果也广播到 state_topic */
            if (env.out_json) *env.out_json = out;
            else free(out);
            if (env.done_sem) xSemaphoreGive((SemaphoreHandle_t)env.done_sem);
        } else {
            deliver_result(&env.route, out);
            free(out);
        }
        cJSON_Delete(env.root);

        /* rev 变化说明真有物理动作；按配置向所有监听者上报 event:change */
        if (relay_driver_rev() != rev0 && config_get()->relay.report_change)
            proto_broadcast_event(PROTO_EV_CHANGE, "cmd", NULL, 0);
    }
}

/** @brief 生成 dev id（WiFi STA MAC 后两字节）、建队列与 relay 任务 */
esp_err_t proto_core_init(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_dev, sizeof(s_dev), "relay-s3-%02x%02x", mac[4], mac[5]);
    s_queue = xQueueCreate(RELAY_QUEUE_LEN, sizeof(cmd_envelope_t));
    if (!s_queue) return ESP_ERR_NO_MEM;
    if (xTaskCreate(relay_task, "relay", 6144, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "归一化层就绪 dev=%s proto=v%d", s_dev, RELAY_PROTO_VER);
    return ESP_OK;
}

esp_err_t proto_register_sender(proto_src_t src, proto_send_cb cb, void *user)
{
    if ((int)src < 1 || (int)src > 4) return ESP_ERR_INVALID_ARG;
    s_senders[(int)src].cb = cb;
    s_senders[(int)src].user = user;
    return ESP_OK;
}

esp_err_t proto_register_broadcast(proto_broadcast_cb cb)
{
    if (s_bcast_n >= (int)(sizeof(s_bcast) / sizeof(s_bcast[0]))) return ESP_ERR_NO_MEM;
    s_bcast[s_bcast_n++] = cb;
    return ESP_OK;
}

esp_err_t proto_submit(cmd_envelope_t *env)
{
    if (!env || !env->root) return ESP_ERR_INVALID_ARG;
    env->received_ms = now_ms();
    env->sync = false;
    if (xQueueSend(s_queue, env, 0) != pdTRUE) {
        char *e = make_error(4004, NULL, "command queue full");
        deliver(&env->route, e);
        free(e);
        cJSON_Delete(env->root);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/**
 * @brief HTTP 专用同步入口：入队后等 relay 任务回填响应体。
 * @note  队列满或超时都返回 error JSON 而非错误码，保证 HTTP 总能得到协议内响应。
 */
esp_err_t proto_submit_sync(cmd_envelope_t *env, char **out_json)
{
    if (!env || !env->root || !out_json) return ESP_ERR_INVALID_ARG;
    /* 结果容器放堆上：即使等待超时，relay 任务稍后写入也不会踩到已失效的栈 */
    typedef struct { char *json; SemaphoreHandle_t sem; } sync_res_t;
    sync_res_t *res = calloc(1, sizeof(sync_res_t));
    if (!res) return ESP_ERR_NO_MEM;
    res->sem = xSemaphoreCreateBinary();
    if (!res->sem) { free(res); return ESP_ERR_NO_MEM; }
    env->received_ms = now_ms();
    env->sync = true;
    env->done_sem = res->sem;
    env->out_json = &res->json;
    *out_json = NULL;
    if (xQueueSend(s_queue, env, 0) != pdTRUE) {
        vSemaphoreDelete(res->sem);
        free(res);
        *out_json = make_error(4004, NULL, "command queue full");
        cJSON_Delete(env->root);
        return ESP_OK;
    }
    if (xSemaphoreTake(res->sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        *out_json = make_error(5001, NULL, "execute timeout");
        return ESP_OK;   /* res 故意不释放：relay 任务仍持有指针 */
    }
    *out_json = res->json;
    vSemaphoreDelete(res->sem);
    free(res);
    return ESP_OK;
}

/**
 * @brief 主动上报 state：先广播给 WS/SSE，再按需旁路到 MQTT。
 * @note  cause="cmd" 时跳过 MQTT，因为命令应答已经发过一次，避免重复消息。
 */
esp_err_t proto_broadcast_event(proto_event_t ev, const char *cause, const uint8_t *chs, int n)
{
    relay_point_t pts[RELAY_MAX_CH];
    int np = collect_points(chs, n, pts);
    char *s = make_state(ev, NULL, cause, "ok", pts, np, NULL, false);
    broadcast_all(s);   /* WS 客户端 / SSE 订阅者 */
    /* 命令引起的状态变化，MQTT 侧已由 mqtt_side_broadcast 发过应答，避免重复 */
    if (cause && strcmp(cause, "cmd") != 0) mqtt_side_broadcast(s);
    free(s);
    return ESP_OK;
}

char *proto_build_snapshot(proto_event_t ev, const char *ref, const char *cause)
{
    relay_point_t pts[RELAY_MAX_CH];
    int n = collect_points(NULL, 0, pts);
    return make_state(ev, ref, cause, "ok", pts, n, NULL, false);
}

char *proto_error_json(int code, const char *ref, const char *hint)
{
    return make_error(code, ref, hint);
}

char *proto_build_hello(void)
{
    cJSON *o = base("hello");
    cJSON_AddNumberToObject(o, "proto", RELAY_PROTO_VER);
    cJSON_AddStringToObject(o, "fw", RELAY_FW_VER);
    cJSON_AddNumberToObject(o, "channels", config_get()->relay.count);
    cJSON_AddNumberToObject(o, "rev", relay_driver_rev());
    const char *caps[] = {"set","get","pulse","ping","ack","sse","ws","mqtt","http"};
    cJSON *arr = cJSON_CreateStringArray(caps, 9);
    cJSON_AddItemToObject(o, "capabilities", arr);
    return dump(o);
}

/* 点动结束：定时器回调投递一条内部 off 命令，仍由 relay 任务执行 GPIO */
/**
 * @brief 点动定时器回调：伪造一条内部 set off 命令重新入队。
 * @note  不直接调用 relay_driver_set，保证 GPIO 仍只由 relay 任务写。
 */
static void pulse_off_cb(void *arg)
{
    uint8_t ch = (uint8_t)(uintptr_t)arg;
    char body[160];
    snprintf(body, sizeof(body),
             "{\"v\":2,\"type\":\"cmd\",\"id\":\"int-off-%u-%u\",\"action\":\"set\","
             "\"targets\":[{\"ch\":%u,\"value\":\"off\"}]}",
             (unsigned)ch, (unsigned)(esp_timer_get_time() / 1000), (unsigned)ch);
    cJSON *root = cJSON_Parse(body);
    if (!root) return;
    cmd_envelope_t env = {0};
    env.route.src = PROTO_SRC_HTTP;   /* 不需要回投 */
    env.root = root;
    proto_submit(&env);
}

esp_err_t proto_schedule_pulse_off(uint8_t ch, uint32_t ms)
{
    esp_timer_handle_t t = NULL;
    esp_timer_create_args_t a = {
        .callback = pulse_off_cb,
        .arg = (void *)(uintptr_t)ch,
        .name = "pulse_off",
    };
    esp_err_t e = esp_timer_create(&a, &t);
    if (e != ESP_OK) return e;
    return esp_timer_start_once(t, (uint64_t)ms * 1000);
}

const char *proto_dev_id(void) { return s_dev; }
