# ESP32-S3 多协议继电器控制系统（ESP-IDF v6.1）

> MQTT 保持 v2 应用层 JSON 协议；网页 HTTP 和 TCP Client 使用轻量文本指令，设备内部仍统一排队执行 GPIO。
> 本仓库同时包含**方案设计**与**可编译的完整源码**（`main/` + `components/` + 根目录工程文件），
> 控制台 UI 参考智嵌物联（ZQWL）GE 串口服务器风格。

---

## 1. 目标与范围

| 项目 | 说明 |
|---|---|
| 主控 | ESP32-S3（ESP-IDF **v6.1**，推荐 v6.1.3） |
| 功能 | 8 路继电器开关 / 查询 / 点动、状态主动上报、确认与错误应答 |
| 传输 | MQTT 保持 JSON；TCP Client 和 HTTP 使用文本指令；WebSocket 启用时，GPIO 页面优先使用 v2 JSON 长连接 |
| 网络 | STA 模式，DHCP 动态 IP 或静态 IP，控制台可切换 |
| 管理 | 浏览器访问 `http://<设备IP>/` → 登录页 → 控制台 |
| 配置 | WiFi、IP、各协议主题/URI/端点、账号密码全部可在控制台修改并存 NVS |
| 安全 | 管理面 session token；首次登录强制改密；boot guard 防配置锁死 |

**核心设计原则**：MQTT 继续使用 v2 JSON；HTTP/TCP 文本指令在适配器入口转换为内部命令，再由同一个 relay 任务执行，避免网页控制绑定 MQTT 报文格式。

---

## 2. 协议 v2 优化说明

相对 v1 的 8 项改进，是本轮优化的重点：

| # | 优化 | 解决的问题 |
|---|---|---|
| 1 | 信封新增 `dev`、`seq`，`ts` 改为毫秒 | 多设备共用 broker 时无法区分来源；无法检测上行消息丢失 |
| 2 | `ack` 字段改为 `ref`，并新增独立 `type:"ack"` | "确认"与"最终结果"混在一起，无法做两阶段确认 |
| 3 | 新增 `ack_mode`：`final` / `both` | 不同传输对确认粒度需求不同，由协议字段统一表达 |
| 4 | `set`/`get` 的 `channels` 统一为 `targets` 对象数组；省略 = 全部 | 同一字段在不同 action 下形态不一致（对象数组 vs 数字数组） |
| 5 | 状态新增 `rev`、`event:snapshot`、`cause`、`failed[]` | 无法判断是否需要全量同步；批量部分失败缺少逐路明细 |
| 6 | 错误新增 `hint`、`detail{}`，错误码分组细化 | 控制台无法给出可操作的提示 |
| 7 | 新增 `type:"hello"` 能力协商 | 前端要硬编码通道数，换设备就得改页面 |
| 8 | 新增 `action:"pulse"` 点动与 `ttl` 命令有效期 | 继电器点动常用；网络积压时陈旧命令会误动作 |

**状态补偿机制**：设备每次实际上报 `seq` 递增，每次状态变化 `rev` 递增。客户端发现 `seq` 跳号或 `rev` 落后，就发 `action:"get"` 请求 `event:"snapshot"` 全量状态，避免丢包后 UI 长期不一致。

---

## 3. MQTT/WS 应用层 JSON 协议（v2）

### 3.1 信封（所有消息共有）

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `v` | int | 是 | 协议版本，固定 `2` |
| `type` | string | 是 | `cmd` / `ack` / `state` / `error` / `hello` |
| `dev` | string | 上行必填 | 设备 ID（如 `relay-s3-a1b2`），下行可省略表示本机 |
| `id` | string | cmd 必填 | 命令 ID，控制端生成，兼作幂等键（≤31 字符） |
| `ref` | string | ack/state 应答必填 | 关联的命令 ID；主动上报为 `null` |
| `ts` | int64 | 是 | Unix **毫秒** |
| `seq` | int | 上行必填 | 设备上行消息单调递增序号，用于丢包检测 |
| `src` | string | 否 | 来源标识 `console` / `mqtt` / `ws` / `http` / `tcp` |

### 3.2 命令（下行 `type:"cmd"`）

| 字段 | 说明 |
|---|---|
| `action` | `set` / `get` / `pulse` / `ping` |
| `targets` | 对象数组；`set` 用 `{"ch":1,"value":"on"}`，`get` 用 `{"ch":1}`，`pulse` 用 `{"ch":3,"ms":500}`；**省略表示全部通道** |
| `ack_mode` | `final`（默认，只回最终结果）/ `both`（先回 ack 再回 state/error） |
| `ttl` | 可选，命令有效期毫秒；过期回 `4003` |

`value` 取值：`"on"` / `"off"` / `"toggle"`。

```json
{
  "v": 2,
  "type": "cmd",
  "id": "c-7f3a01",
  "dev": "relay-s3-a1b2",
  "ts": 1766150000123,
  "src": "console",
  "action": "set",
  "ack_mode": "both",
  "ttl": 5000,
  "targets": [
    {"ch": 1, "value": "on"},
    {"ch": 2, "value": "toggle"}
  ]
}
```

查询全部 / 查询指定路：

```json
{"v":2,"type":"cmd","id":"c-7f3a02","ts":1766150001000,"action":"get"}
{"v":2,"type":"cmd","id":"c-7f3a03","ts":1766150001100,"action":"get","targets":[{"ch":1},{"ch":2}]}
```

点动：

```json
{"v":2,"type":"cmd","id":"c-7f3a04","ts":1766150001200,
 "action":"pulse","targets":[{"ch":3,"ms":500}]}
```

### 3.3 确认（上行 `type:"ack"`，仅 `ack_mode:"both"`）

```json
{"v":2,"type":"ack","dev":"relay-s3-a1b2","ref":"c-7f3a01",
 "ts":1766150000140,"seq":41,"phase":"accepted","code":0}
```

`phase`：`accepted`（已校验入队）/ `executing`（开始执行）。HTTP 因单请求单响应，自动降级为 `final`，最终响应带 `ack_suppressed:true`。

### 3.4 状态 / 最终结果（上行 `type:"state"`）

命令应答与主动上报**同格式**，靠 `ref` 与 `event` 区分：

```json
{
  "v": 2,
  "type": "state",
  "dev": "relay-s3-a1b2",
  "ref": "c-7f3a01",
  "event": "exec",
  "ts": 1766150000180,
  "seq": 42,
  "rev": 137,
  "result": "ok",
  "cause": "cmd:c-7f3a01",
  "channels": [
    {"ch": 1, "value": "on",  "physical": 1},
    {"ch": 2, "value": "on",  "physical": 1}
  ],
  "failed": []
}
```

主动上报（`ref:null`）：

```json
{"v":2,"type":"state","dev":"relay-s3-a1b2","ref":null,"event":"change",
 "ts":1766150002300,"seq":43,"rev":138,"cause":"interlock",
 "channels":[{"ch":2,"value":"off","physical":0}]}
```

全量快照（`action:get` 且 targets 省略）：`event:"snapshot"`，`channels` 为全部通道。

| 字段 | 说明 |
|---|---|
| `event` | `exec` / `change` / `boot` / `periodic` / `snapshot` |
| `result` | `ok` / `partial`（部分成功，明细在 `failed[]`） |
| `rev` | 状态版本号，每次实际状态变化 +1 |
| `cause` | `cmd:<id>` / `boot` / `interlock` / `pulse` / `periodic` |
| `physical` | 实际物理电平；低电平有效模块下与 `value` 不同 |
| `failed` | `[{"ch":9,"code":2001,"message":"..."}]` |

### 3.5 错误（上行 `type:"error"`）

```json
{"v":2,"type":"error","dev":"relay-s3-a1b2","ref":"c-7f3a09",
 "ts":1766150003200,"seq":44,"code":2001,
 "message":"channel 9 out of range","hint":"valid range is 1..8","detail":{"ch":9}}
```

| 错误码 | 含义 |
|---|---|
| 1001 | JSON 解析失败 |
| 1002 | 协议版本不支持 |
| 1003 | 未知 `type` / `action` |
| 1004 | 缺少必填字段 |
| 1005 | 字段类型或取值非法 |
| 1006 | 消息体过大 |
| 2001 | 通道越界 |
| 2002 | 互锁规则禁止 |
| 2003 | `value` 非法 |
| 2004 | targets 为空或重复 |
| 2005 | 目标设备 ID 不匹配 |
| 3001 | 未认证 / token 失效 |
| 3002 | 签名无效 |
| 3003 | 无权限 |
| 4001 | GPIO 执行失败 |
| 4002 | NVS 写入失败 |
| 4003 | 命令已过期（ttl） |
| 4004 | 队列满 / 设备忙 |
| 5001 | 内部错误 |

### 3.6 能力协商（上行 `type:"hello"`）

WS 连接建立、MQTT 上线时设备主动发送一次：

```json
{"v":2,"type":"hello","dev":"relay-s3-a1b2","ts":1766150000050,"seq":1,
 "proto":2,"fw":"1.0.0","channels":8,"rev":137,
 "capabilities":["set","get","pulse","ping","ack","sse","ws","mqtt","http"]}
```

前端据此动态渲染通道数量，**不再硬编码**。

### 3.7 MQTT/WS JSON 与 HTTP/TCP 文本入口

| 传输 | 命令承载 | 状态承载 | 可配置项 |
|---|---|---|---|
| MQTT | 发布 JSON 到 `cmd_topic` | 命令应答及状态上报只发到 `state_topic` | Broker URI、端口、用户/密码、`cmd_topic`、`state_topic`、QoS、retain |
| **TCP Client** | 服务器下发一行文本指令，通常以 `\n` 结束，也接受末尾静默 200 ms 后的完整文本命令 | 同 socket 回送一行文本结果；上线推 `READY`，空闲推 `: ping` | `host`、`port`、`client_id`、`reconnect_ms`、`keepalive_s` |
| WebSocket | 发送 Text Frame（UTF-8 JSON） | 同连接回送 Text Frame；`hello` 在连接建立时发送 | 模式、URI、path、子协议 |
| HTTP | `POST /api/relay`，`Content-Type: text/plain` 时使用文本指令；仍兼容 v2 JSON | 文本指令立即返回 `QUEUED`，实际状态由 `GET /api/state` 或 SSE 返回；JSON 请求保持原响应 | `cmd_path`、`state_path`、`events_path`、是否强制 token |

MQTT 的发布、订阅和上报 JSON 不变。MQTT、TCP Client、WebSocket 服务端最多启用其中一个。网页 HTTP 控制请求会转换成内部命令，执行结果只送到当前选中的通信通道。GPIO 页面在 WebSocket 可用时通过同一连接收发 v2 JSON，收到 `hello` 后按通道数渲染并关闭 SSE。WS 不可用时，页面通过 HTTP 文本命令和 SSE 接收本页操作结果。已发出的命令断线后不自动重试，页面重新读取状态。

---

## 4. 系统架构

```mermaid
flowchart TB
    subgraph FE["浏览器"]
        Login["登录页"]
        Console["控制台：配置 + 命令 + 状态看板"]
        Login --> Console
    end
    subgraph DEV["ESP32-S3 固件"]
        Normalizer["协议归一化层 relay_proto.c<br/>解析 → 校验 → 队列 → 统一应答"]
        Task["单一 relay 任务（唯一 GPIO 写者）"]
        Mqtt["transport_mqtt/mqtt_adapter.c"]
        Tcp["transport_tcp/tcp_adapter.c"]
        Ws["transport_ws/ws_adapter.c"]
        Http["transport_http/http_adapter.c"]
        Driver["relay_driver.c<br/>GPIO · 互锁 · 状态缓存 · NVS"]
        Config["config_store.c · NVS"]
        Auth["auth.c · token"]
        Net["net_manager.c · DHCP/静态IP"]
        Mqtt -->|envelope| Normalizer
        Tcp -->|换行分帧 → envelope| Normalizer
        Ws -->|envelope| Normalizer
        Http -->|submit_sync| Normalizer
        Normalizer --> Task --> Driver
        Driver -->|state/error JSON| Normalizer
        Normalizer -->|reply_to 回投| Mqtt
        Normalizer -->|按 socket 回投| Tcp
        Normalizer -->|fd 广播| Ws
        Normalizer -->|同步响应 / SSE| Http
        Config --> Net
        Config --> Mqtt
        Auth --> Http
    end
    Console -->|HTTP 管理 API| Http
    Console -->|POST /api/relay| Http
    Console -->|ws://IP/ws| Ws
    Broker["MQTT Broker"] <--> Mqtt
    TcpServer["远端 TCP 服务器"] <--> Tcp
    Net --> FE
```

### 归一化层与传输解耦的三个机制

1. **发送回调注册表**：适配器启动时注册 `proto_send_cb(src, cb, user)`；归一化层只调回调，不知道 topic / fd / httpd_req。
2. **`reply_route_t`**：`src` + `reply_ctx` + `reply_to` + `text_mode`。MQTT/WS 使用 JSON，HTTP/TCP 文本入口使用 `text_mode`，TCP socket 仍由适配器持有。
3. **同步 / 异步双入口，唯一执行者**：
   - MQTT / WS / TCP 用 `proto_submit()` 入队后立即返回；
   - HTTP JSON 请求使用 `proto_submit_sync()` 保持兼容；HTTP 文本指令使用 `proto_submit()`，立即返回 `QUEUED`；
   - 两条路径都由**同一个 relay 任务**执行 GPIO，天然串行化，无并发写冲突。

### 命令处理流程

```
适配器收字节 → 填 reply_route_t → proto_submit / proto_submit_sync
  → relay 任务出队
  → 校验 v / type / id / dev / ttl / schema（失败 → error）
  → ack_mode:both 时先发 ack(phase:accepted)
  → 校验通道范围 / 互锁
  → 驱动层原子执行（批量失败整批回滚）
  → 更新 rev，生成 state
  → 命令结果回送到发起命令的传输通道
  → 网页 HTTP 命令的执行结果发送到当前选中的通信通道
  → 其他状态变化按 relay.report_change 设置发送
```

**幂等**：`id` 最近 64 条环形缓存，重复 ID 直接回上次结果，不重复动作。
**丢包补偿**：客户端发现 `seq` 跳号 → 发 `action:get` 拉 `event:snapshot`。

---

## 5. 网络、认证与配置

### 5.1 启动流程

```
config_store_init() → auth_init()
  → relay_driver_init()（按 restore 策略恢复）
  → net_manager_init()（WiFi STA/AP → DHCP/静态 IP，拉起 boot key / boot guard / 断网守护）
  → proto_core_init()（建命令队列与 relay 任务）
  → http_adapter_start()（httpd + 全部 URI）
  → ws_adapter_start()（复用 httpd 实例）
  → mqtt_adapter_start() → tcp_adapter_start()
  → proto_broadcast_event(EV_BOOT)
  → boot guard 60s 观察窗
```

### 5.2 动态 / 静态 IP

- `esp_netif_dhcpc_stop()` + `esp_netif_set_ip_info()` 切静态；`esp_netif_dhcpc_start()` 切 DHCP。
- 控制台保存配置 → 写 NVS → 起一个延迟任务重配 netif（避免把当前 HTTP 连接打断）→ 前端跳到新 IP。
- **安全网**：
  - `boot guard`：启动 60 秒内无成功登录 → 自动回退 DHCP，串口打印新 IP；
  - BOOT 键（GPIO0）长按 5 秒 → 清 IP 与认证配置，恢复默认；
  - 静态 IP / 网关 / 掩码不合法时拒绝保存。

### 5.3 首次配网（源码已实现）

设备没有 WiFi 账号时不可能凭空连上路由器，也就无法通过 IP 打开控制台，因此 `net_manager.c` 内置了配网闭环：

```
NVS 中 wifi.ssid 为空
  → 启动 SoftAP 热点 ESP32S3-Relay-XXXX（开放，IP 192.168.4.1）
  → HTTP Server 照常启动，浏览器打开 http://192.168.4.1
  → 登录（admin / admin123）→ 控制台填写 SSID / 密码 → 保存
  → config_post_handler 检测 WiFi 配置变化 → 延迟 1.5s 重配网络
  → 销毁 AP netif、切 STA、连接路由器、取新 IP
  → 前端按提示跳转新地址（AP 模式保存后自动跳回 192.168.4.1 的提示页）
```

串口始终会打印最终 IP。BOOT 键长按 5 秒可随时清空 WiFi 配置，重新进入 AP 配网。

### 5.4 认证

- 首次启动默认 `admin` / `admin123`，`must_change:true`，登录后强制改密；
- 密码 `SHA-256(salt || password)` 迭代 10000 轮 + 16 字节随机 salt，存 NVS，禁止明文；
- 登录成功签发 32 字节随机 token，Cookie `SID=<hex>; HttpOnly; SameSite=Lax; Path=/`，TTL 30 分钟；
- 连续失败 5 次锁定 60 秒；所有管理 API 校验 token；
- 数据面命令可选 `auth.sig` HMAC 校验（默认关闭，控制台可开）；
- 生产建议 HTTPS/WSS，不要把裸 HTTP 暴露到公网。

### 5.5 配置 schema（NVS blob `relay_cfg`）

```json
{
  "cfg_ver": 3,
  "wifi":  {"ssid":"my-wifi","password":"********","hostname":"relay-s3"},
  "ip":    {"mode":"dhcp","static":{"addr":"192.168.1.50","gw":"192.168.1.1","mask":"255.255.255.0","dns":"192.168.1.1"}},
  "auth":  {"user":"admin","must_change":false,"token_ttl":1800},
  "protocols": {
    "mqtt": {"enabled":true,"uri":"mqtt://192.168.1.10:1883","user":"","password":"",
             "cmd_topic":"relay/cmd","state_topic":"relay/state","qos":1,"retain":false,"always_broadcast":true},
    "ws":   {"enabled":true,"mode":"server","uri":"ws://192.168.1.10:9000/ws","path":"/ws","subprotocol":"relay.v2"},
    "http": {"enabled":true,"cmd_path":"/api/relay","state_path":"/api/state","events_path":"/api/events","require_token":true},
    "tcp":  {"enabled":false,"host":"192.168.1.10","port":9000,"client_id":"relay-s3",
             "reconnect_ms":3000,"keepalive_s":60,"always_broadcast":true}
  },
  "system": {"offline_reboot_min":0},
  "relay": {"count":8,"restore":"last","interlock":[[1,2]],"min_interval_ms":200,"report_change":true}
}
```

密码 hash / salt 单独存 `auth` 命名空间，`GET /api/config` **不返回敏感字段**。
`cfg_ver` 由 2 提升到 3（新增 `protocols.tcp` 与 `system.offline_reboot_min`），旧 NVS blob 会自动判为无效并回落出厂默认值，属预期行为。

### 5.6 配置热更新矩阵

| 配置项 | 生效方式 |
|---|---|
| MQTT topic / QoS / broker URI | 断开重连 MQTT 客户端 |
| TCP host / port / 心跳 / 广播 | `tcp_adapter_restart()` 立即断开并按新配置重连 |
| WS path / 子协议 | 重启 WS 适配器 |
| HTTP 端点路径 | 重启 httpd（URI 注册不可动态改） |
| WiFi 账号 / IP 模式 / 地址 | 延迟任务重配 netif，前端跳转新 IP |
| 继电器路数 / 互锁 / 引脚 | 热更新驱动层 |
| 断网重启阈值 | 守护任务每 10 秒读取配置，无需重启 |
| 账号密码 | 立即生效，旧 token 全失效 |

---

## 6. HTTP 管理 API

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 未登录跳 `/login`，已登录进控制台 |
| GET | `/login` | 登录页 |
| POST | `/api/login` | `{"user":"...","pass":"..."}` → Set-Cookie |
| POST | `/api/logout` | 注销 |
| POST | `/api/password` | 修改密码 |
| GET | `/api/config` | 读配置（脱敏） |
| POST | `/api/config` | 部分更新并应用（返回重启项） |
| POST | `/api/config/reset` | 恢复出厂并重启 |
| POST | `/api/reboot` | 重启设备（先回 200 再延迟 1.5s 重启） |
| GET | `/api/wifi/scan` | 扫描附近 AP，返回 `{"aps":[{"ssid","rssi","auth"}]}` |
| GET | `/api/status` | 设备名 / 型号 / 固件 / MAC / 堆内存 / 运行时长 / IP / 各通道启用与 TCP 连接状态 |
| POST | `/api/relay` | 文本指令入口（`Content-Type: text/plain`）；仍兼容 body = v2 cmd JSON |
| GET | `/api/state` | 协议格式的全量状态快照 |
| GET | `/api/events` | SSE 流式推送 state / hello |
| GET | `<ws.path>` | WebSocket 升级端点 |

---

## 7. 工程结构与源码

工程采用 ESP-IDF 标准布局：**顶层 CMake + main 入口组件 + components 自定义组件库**。
`components/` 下每个目录都是一个独立组件，均自带 `CMakeLists.txt` 与 `Kconfig`；
`main/` 只保留启动编排与业务核心（core / system）。层与层之间只通过
`components/relay_contract/include/` 下的契约头通信。

```
ESP32S3_Relay_MultiProtocol/
├── CMakeLists.txt                    # 【总指挥】定义项目名称，引入 IDF 构建系统
├── sdkconfig / sdkconfig.old         # 【配置结果】menuconfig 生成的最终配置（自动生成）
├── sdkconfig.defaults                # 【配置模板】团队共享的默认配置
├── idf_component.yml                 # 顶层依赖：idf >= 6.0
├── partitions.csv                    # factory 0x1F0000 分区表
├── dependencies.lock                 # 组件管理器锁文件（自动生成）
├── README.md
│
├── main/                             # 【主组件】入口 + 业务核心
│   ├── CMakeLists.txt                # 声明 core/ system/ 源与 REQUIRES 组件
│   ├── Kconfig.projbuild             # 项目级菜单：Relay Application
│   ├── idf_component.yml             # espressif/cjson + espressif/mqtt
│   ├── app_main.c                    # 启动编排（按依赖顺序初始化各层）
│   ├── core/
│   │   ├── relay_proto.c             # 归一化层：队列、relay 任务、统一 JSON
│   │   └── relay_driver.c            # GPIO / 互锁 / 状态缓存 / rev / NVS
│   └── system/
│       ├── config_store.c            # NVS 配置 / schema 校验 / 脱敏导出
│       ├── auth.c                    # SHA-256 KDF / session token
│       └── net_manager.c             # STA-AP / DHCP-静态IP / boot guard / 断网重启
│
├── components/                       # 【模块库】自己写的组件，每个独立可复用
│   ├── relay_contract/               # 契约接口组件（无 .c，纯头文件）
│   │   ├── CMakeLists.txt            # INCLUDE_DIRS include/
│   │   ├── Kconfig                   # 设备显示名
│   │   └── include/                  # 8 个契约头：relay_system.h + 7 个 API 头
│   │
│   ├── transport_mqtt/               # MQTT 运输管道
│   │   ├── CMakeLists.txt
│   │   ├── Kconfig                   # 上线 hello 开关
│   │   └── mqtt_adapter.c
│   ├── transport_ws/                 # WebSocket 服务端管道
│   │   ├── CMakeLists.txt
│   │   ├── Kconfig
│   │   └── ws_adapter.c
│   ├── transport_http/               # REST / 命令端点 / SSE 管道
│   │   ├── CMakeLists.txt
│   │   ├── Kconfig                   # URI 上限 / SSE 心跳
│   │   └── http_adapter.c
│   ├── transport_tcp/                # 【新增】TCP Client 运输管道
│   │   ├── CMakeLists.txt
│   │   ├── Kconfig                   # 任务栈 / 接收缓冲 / 连接超时
│   │   └── tcp_adapter.c
│   │
│   └── web_console/                  # 内嵌 Web 控制台组件
│       ├── CMakeLists.txt            # EMBED_TXTFILES 内嵌两个 HTML
│       ├── Kconfig                   # Cache-Control 头
│       ├── web_ui.c                  # 页面输出与二进制段符号
│       └── web/
│           ├── login.html            # 登录页（深色顶栏风格）
│           └── console.html          # ZQWL 风格多页面控制台
│
├── managed_components/               # 组件注册表下载（自动生成）
└── build/                            # 【编译垃圾堆】中间文件与 bin（自动生成）
```

**为什么契约头也搬进 components/**：IDF 中 `main` 会自动依赖全部组件，若组件反过来
`REQUIRES main` 就会形成依赖环；因此把公共头放进 `relay_contract` 接口组件，
由 main 与所有 transport 组件共同 `REQUIRES`，链接时实现符号仍由 main 的库提供。

### 7.1 分层与契约

`relay_system.h` 只放**类型与常量**；每个模块的 API 单独一个头文件，实现文件只 include 自己依赖的头，避免一个巨型头文件把各层耦合起来。依赖方向为单向：

```
app_main → transport_* / core / system（编排）
transport_* → relay_contract（投递信封 + 注册发送回调 + 只读配置）
relay_proto.c → relay_driver.h（唯一写 GPIO 的调用方）
所有层    → config_store.h（只读配置快照）
```

适配器通过「发送回调注册表 + `reply_route_t`」把传输细节反转注入归一化层，因此 `core/` 里没有任何 `mqtt` / `websocket` / `httpd` / `lwip` 头文件。

### 7.2 注释约定

全部源码采用 Doxygen 风格注释，约 23% 行为注释行：

- **文件头**：`@file` / `@brief` + 所属层、职责、线程模型与所有权约束；核心层另加 `@section thread`、`@section memory` 说明；
- **头文件**：每个配置结构体、常量、函数都有 `@brief` / `@param` / `@return` / `@note`；
- **实现文件**：静态辅助函数、关键算法（幂等缓存、互锁、常数时间比较、SSE 队列丢弃策略、boot guard）与易踩坑处（如 `REG` 宏参数名不能叫 `method`、`esp_mqtt_event_t.data` 非 NUL 结尾）都有解释性注释；
- **前端页面**：HTML 头注明对应后端端点，`<script>` 开头列出 JS 分区。

`main/idf_component.yml`（ESP-IDF v6.1 必需）：

```yaml
dependencies:
  idf: ">=6.0"
  espressif/cjson: "*"        # v6 起 cJSON 不再内置，旧组件名 "json" 已不存在
  espressif/mqtt: "^1.2.0"    # esp-mqtt 也已移入组件注册表
```

托管组件落盘名为 `espressif__cjson` / `espressif__mqtt`，**不会自动进入 include 路径**，因此 `main/CMakeLists.txt` 的 `REQUIRES` 必须显式列出这两个名字，并保留 `esp_http_server`、`esp_driver_gpio` 等 v6 起不再默认全量引入的组件。

`sdkconfig.defaults` 关键项：

| 配置项 | 作用 |
|---|---|
| `CONFIG_IDF_TARGET="esp32s3"` | 锁定目标芯片，避免未执行 `set-target` 时按默认 esp32 配置 |
| `CONFIG_PARTITION_TABLE_CUSTOM=y` + `CUSTOM_FILENAME="partitions.csv"` | 启用 0x1F0000 app 分区；默认的 `single_app` 只有 1MB，本工程固件约 1.0MB 会几乎占满 |
| `CONFIG_ESPTOOLPY_FLASHSIZE_2MB=y` | 与分区表末尾地址 0x200000 匹配 |
| `CONFIG_HTTPD_WS_SUPPORT=y` | 打开 httpd 的 WebSocket 服务端支持 |
| `CONFIG_ESP_TASK_WDT_EN=y` / `CONFIG_FREERTOS_HZ=1000` | 任务看门狗与 1ms 时基 |

### 7.3 控制台 UI（ZQWL 风格）

`components/web_console/web/console.html` 按参考截图重做：深色顶栏（品牌 + 语言 + 重启 / 退出）、
深蓝侧栏（选中项黄绿高亮）、白色内容区、蓝色标题、右对齐标签表单、蓝灰渐变按钮。
单个 HTML 内做 SPA 页面切换，无外部 CDN 依赖，由 `EMBED_TXTFILES` 编译进 `.rodata`。

| 页面 | 内容 | 后端 |
|---|---|---|
| 系统信息 | 名称 / 型号 / 固件 / 设备ID / MAC / 剩余内存 / 运行时间 / IP / 协议版本 / 通道状态、断网重启阈值、重启设备、恢复出厂 | `/api/status`、`/api/reboot`、`/api/config/reset`、`/api/config` |
| 网络 | IP 类型（DHCP / 静态）、IP / 掩码 / 网关 / DNS、IPv6 预留 | `/api/config` 的 `ip` 分组 |
| TCP Client | 启用、服务器、端口、设备ID、Keepalive、重连间隔、主动上报、SSL 预留、连接状态徽标、帧格式说明 | `/api/config` 的 `protocols.tcp`、`/api/status` |
| MQTT 设置 | 启用、协议、服务器 + 端口（合成 `uri`）、用户名/密码、QOS、订阅 / 发布 Topic、retain、结果广播 | `/api/config` 的 `protocols.mqtt` |
| GPIO 控制 | X1..X8 点阵与继电器开关图形、全开 / 全关、协议命令手工发送、响应日志；SSE 实时刷新 | `<cmd_path>`、`<state_path>`、`<events_path>` |
| 继电器设置 | 路数、GPIO 引脚、上电恢复、最小间隔（兼容字段）、主动上报、低电平有效、互锁组 | `/api/config` 的 `relay` 分组 |
| WiFi | 模式（STA / AP）、SSID + 搜索、密码、加密/连接模式说明、信号强度、扫描结果 | `/api/config` 的 `wifi`、`/api/wifi/scan`、`/api/status` |
| 高级功能 | 已实现的 5 个开关 + 明确标注「预留、不可勾选」的 4 项（NTP / 串口 / TCP 桥接 / Modbus） | `/api/config` |
| 密码 | 原密码 / 新密码 / 确认新密码 | `/api/password` |

登录页同步改为同一套深色顶栏 + 渐变按钮风格。控制台所有配置保存都走**部分更新**
（POST `/api/config` 只提交当前页面分组），密码字段为 `********` 时不回写，避免覆盖 NVS 原值。
GPIO 页面使用 HTTP 文本指令，点击后立即显示排队结果，并通过 SSE 更新状态。MQTT 页面仍显示并使用 README 定义的 v2 JSON 发布/订阅协议。

> 未实现的功能一律以禁用控件 + 「预留」文案呈现，不伪装成可用开关。

### 7.4 组件级 Kconfig

`main/Kconfig.projbuild` 定义项目级菜单 `Relay Application`；各组件的 `Kconfig` 会进入
menuconfig 的 `Component config`，且配置值在源码中真实使用（不是空壳）：

| 组件 | 配置项 | 用途 |
|---|---|---|
| relay_contract | `RELAY_CONTRACT_DEVICE_NAME` | `/api/status` 的设备名称 |
| transport_http | `RELAY_HTTP_MAX_URI_HANDLERS` / `RELAY_HTTP_SSE_KEEPALIVE_MS` | httpd URI 上限、SSE 心跳 |
| transport_tcp | `RELAY_TCP_TASK_STACK` / `RELAY_TCP_RX_BUFFER` / `RELAY_TCP_CONNECT_TIMEOUT_MS` | TCP 任务栈、接收缓冲、连接超时 |
| transport_mqtt | `RELAY_MQTT_HELLO_ON_CONNECT` | 上线是否推 hello |
| transport_ws | `RELAY_WS_LOG_JOIN` | 客户端接入日志 |
| web_console | `RELAY_WEB_CACHE_CONTROL` | 页面 Cache-Control 头 |
| main | `RELAY_APP_BOOT_BROADCAST` | 启动时是否广播 boot 事件 |

### 编译与烧录

```bash
idf.py set-target esp32s3
idf.py build
idf.py -p COMx flash monitor
```

> **VS Code 报 `There is no CMakeCache.txt. Please try to delete the build directory manually.`**：
> 这是扩展的「Build」任务直接调用 ninja 造成的，它要求 `build/CMakeCache.txt` 已由 CMake 配置阶段生成；
> 首次打开工程、删过 build 目录、或切换过目标芯片时必然报这条，与源码无关。
> 先在 ESP-IDF 终端执行一次 `idf.py set-target esp32s3`（或 `idf.py reconfigure`）生成 CMakeCache.txt，再点 Build；
> 若 build 目录处于半配置状态，用 `idf.py fullclean` 清理后重建。

`ESP-IDF v6.1.1` + `xtensa-esp-elf 15.2.0` 实测：0 error / 0 warning，固件 `0x1012b0` 字节，app 分区剩余 48%。

首次启动串口会打印 DHCP 分配到的 IP；浏览器打开 `http://<IP>/`，用 `admin` / `admin123` 登录并立即改密。

### 实现边界（诚实说明）

| 项 | 状态 |
|---|---|
| MQTT / TCP Client / WS(server) / HTTP 四通道 + v2 协议 | 已实现，TCP 为换行分帧的客户端管道 |
| `components/` 组件库拆分 + 组件级 Kconfig + ZQWL 风格多页面控制台 | 已实现 |
| 动态/静态 IP、SoftAP 首次配网、boot guard、断网自动重启、登录 token、配置控制台 | 已实现 |
| 配置热应用：按字段变化决定是否重连/重配（memcmp 快照，不做无谓断网） | 已实现 |
| `ack_mode:both` 两阶段确认、`pulse` 点动、`ttl`、幂等、rev/seq | 已实现 |
| WS `mode:"client"`（连外部 WS 服务器） | **预留接口**，默认编译 `server` 模式；client 需按所用 `esp_websocket_client` 版本补齐事件注册 |
| `auth.sig` HMAC 数据面签名 | 预留字段，默认关闭 |
| TCP Client 的 SSL/TLS、双通道桥接、NTP、串口透传、Modbus 轮询 | **UI 中明确标注预留**，本工程未实现；TLS 可在 socket 之上叠加 esp-tls |
| HTTPS / WSS / OTA | 后续阶段 |

---

## 8. 验收清单

- [ ] MQTT/WS 保持 v2 JSON；HTTP/TCP 文本指令能转换为同一套 GPIO 动作
- [ ] TCP Client 连上服务器先收 `READY`；按 `\n` 分帧下发文本命令并返回 `OK/ERR`；断线后按 `reconnect_ms` 自动重连
- [ ] `ack_mode:"both"` 在 MQTT / WS 下先收 `ack` 再收 `state`；HTTP 只收一次且 `ack_suppressed:true`
- [ ] 批量 `set` 任一失败 → `result:"partial"` + `failed[]` 明细，或整批回滚 `error`
- [ ] 通道越界 `2001`、未认证 `3001`、命令过期 `4003` 均带 `hint`
- [ ] 主动上报 `ref:null,event:"change"`；`action:get` 返回 `event:"snapshot"`
- [ ] 重复 `id` 返回上次结果且 GPIO 不重复动作
- [ ] `seq` 跳号后客户端能靠 `snapshot` 恢复一致状态
- [ ] 静态 IP 配错后 60 秒内自动回退 DHCP；BOOT 键长按恢复出厂
- [ ] NVS 中密码非明文；首次登录强制改密；连续失败锁定
- [ ] `idf.py build` 在 ESP-IDF v6.1 / `esp32s3` 下通过

---

## 9. 参考资料

- ESP-IDF v6.1 发布说明（esp-mqtt 移入组件注册表）：<https://github.com/espressif/esp-idf/releases/tag/v6.1>
- ESP-MQTT 组件：<https://components.espressif.com/components/espressif/mqtt>
- ESP WebSocket Client：<https://docs.espressif.com/projects/esp-protocols/esp_websocket_client/docs/latest/index.html>
- HTTP Server（含 WS 支持）：<https://docs.espressif.com/projects/esp-idf/en/latest/api-reference/protocols/esp_http_server.html>
- ESP-IDF v6.1 API 索引：<https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32s3/api-reference/index.html>

## 10. HTTP/TCP 文本控制协议（V2）

MQTT 保持原有 v2 JSON 发布、订阅和状态上报格式。网页 GPIO 页面与 TCP Client 使用短文本指令，按钮操作不需要构造或等待完整 JSON 事务。

系统信息接口返回设备名称 `ESP32-S3 控制台`、型号 `esp32-S3 Relay`、固件版本 `V2.0`、设备 ID `fengyindong0001`，MAC 从芯片的 Wi-Fi STA 接口实时读取。

指令不区分大小写，每条指令占一行：

```text
SET X1 ON
SET X1 OFF
TOGGLE X1
ALL ON
ALL OFF
GET
GET X3
PULSE X3 500
PING
```

HTTP 使用 `POST /api/relay`，请求头为 `Content-Type: text/plain`。设备立即返回 `QUEUED`，执行后的状态通过当前选中的通道返回，也可以从 `/api/state` 查询。TCP Client 使用相同指令和响应。TCP 发送端应为每条指令加 `\n`，没有换行时设备会在 200 ms 无新字节后执行完整指令。典型响应为 `OK ok rev=18 X1=on` 和 `ERR 2001 channel must be X1..X8`。

GPIO 任务仍然只有一个写入者。HTTP 文本指令和 TCP 指令异步进入队列，原有 HTTP JSON 接口继续兼容。继电器状态改为每批命令只提交一次 NVS，减少 `ALL ON` 与 `ALL OFF` 的等待时间。MQTT、TCP Client、WebSocket 服务端只能启用一个。旧配置里的 `always_broadcast` 字段保留用于兼容。主动状态按所选通信通道上报，网页的降级 HTTP 命令额外通过 SSE 回传自身执行结果。

单路首次实际切换立即执行。同一路在 `min_interval_ms` 内再次改变电平时立即返回忙碌错误，相同状态的重复设置仍可直接成功。互锁断开与点动到期断开不等待最小间隔。跨通道主动广播的 `event:change` 合并窗口为 200 ms，命令执行结果独立回传。
