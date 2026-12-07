# AsyncWebSocket 使用说明

基于 `AsyncTcp`（lwIP raw TCP）+ `AsyncWebServer`（HTTP）之上的 **WebSocket 服务端实现**。
完整支持 RFC 6455：握手升级、文本/二进制帧、分片重组、掩码、PING/PONG 心跳、
CLOSE 关闭码。**不包含客户端实现**（设备作为服务端接收浏览器连接）。

底层依赖：
  - `AsyncConnection` —— TCP 收发与生命周期
  - `SendPool`        —— 无拷贝发送队列
  - `MyBackground`    —— 用户回调执行线程
  - `AsyncWebServer`  —— HTTP 握手升级

---

## 一、架构

```
 浏览器/客户端
       │  HTTP GET /ws（Upgrade: websocket）
       ▼
 ┌─────────────────────────────────────────────┐
 │ AsyncWebSocket（Handler）                   │
 │  - canHandle：检查 URI + Upgrade 头         │
 │  - handleRequest：发送 101 响应             │
 │  - 收到 101 后创建 AsyncWebSocketClient     │
 └──────────────────┬──────────────────────────┘
                    │
                    ▼
 ┌─────────────────────────────────────────────┐
 │ AsyncWebSocketClient（每连接一个）           │
 │  - 接管底层 AsyncConnection                  │
 │  - onData：帧解析（解掩码 / 分片重组）      │
 │  - runQueue：发送消息队列（控制帧优先）      │
 └──────────────────┬──────────────────────────┘
                    │
        ┌───────────┴────────────┐
        │                        │
 ┌──────┴───────┐        ┌───────┴───────┐
 │ AsyncWebSocket│        │ AsyncConnection│
 │  Message      │        │  （lwIP TCP）  │
 │  - Basic      │        └────────────────┘
 │  - Multi      │
 │  - Control    │
 └───────────────┘
```

---

## 二、快速上手

```cpp
#include "AsyncWebServer.h"
#include "AsyncWebSocket.h"

AsyncWebServer  server(80);
AsyncWebSocket   ws("/ws");           // 必须长生命周期（static / 成员）

void Start()
{
    ws.onEvent([](AsyncWebSocket* server, AsyncWebSocketClient* client,
                  AwsEventType type, void* arg, uint8_t* data, size_t len) {
        switch (type) {
            case WS_EVT_CONNECT:
                ESP_LOGI("ws", "client %u connected", client->id());
                server->text(client->id(), "welcome");
                break;

            case WS_EVT_DISCONNECT:
                ESP_LOGI("ws", "client %u disconnected", client->id());
                break;

            case WS_EVT_DATA: {
                // arg 指向 AwsFrameInfo，data/len 是当前帧的数据
                // 分片消息需要根据 pinfo->final 判断最后一帧
                if (len) {
                    // 回显
                    client->text((const char*)data, len);
                }
                break;
            }

            case WS_EVT_PONG:
                break;

            case WS_EVT_ERROR:
                ESP_LOGW("ws", "error on client %u", client->id());
                break;
        }
    });

    server.addHandler(&ws);
    server.Begin();
}
```

**浏览器端**：
```js
const ws = new WebSocket('ws://<esp32-ip>/ws');
ws.onmessage = (e) => console.log('recv:', e.data);
ws.onopen    = ()  => ws.send('hello from browser');
```

---

## 三、核心组件

### 3.1 `AsyncWebSocket`（服务端单例）

| 方法 | 说明 |
|---|---|
| `AsyncWebSocket(uri)` | 构造时绑定 URI（如 `/ws`），`uri` 必须持久 |
| `onEvent(handler)` | 设置全局事件回调 |
| `addHandler` / `server.addHandler(&ws)` | 注册到 HTTP 服务器 |
| `text(id, msg)` / `binary(id, msg)` | 向单个客户端发消息 |
| `textAll(msg)` / `binaryAll(msg)` | 向所有客户端广播 |
| `textAll(buffer)` / `binaryAll(buffer)` | 广播大消息（引用计数 buffer，避免多次拷贝） |
| `message(id, msg)` / `messageAll(msg)` | 发送原始 `AsyncWebSocketMessage*` |
| `ping(id)` / `pingAll()` | 发 PING 控制帧 |
| `Close(id)` / `closeAll(code, msg)` | 发 CLOSE 帧并关闭连接 |
| `count()` | 当前已连接客户端数 |
| `client(id)` | 按 ID 取客户端指针 |
| `availableForWriteAll()` / `availableForWrite(id)` | 检查发送队列是否有空位 |
| `cleanupClients(maxClients)` | 超过上限时关闭最早连接 |
| `enable(bool)` | 启用/禁用 handler |

### 3.2 `AsyncWebSocketClient`（每连接一个）

| 方法 | 说明 |
|---|---|
| `id()` | 客户端 ID（自增，uint16） |
| `status()` | `WS_CONNECTED` / `WS_DISCONNECTING` / `WS_DISCONNECTED` |
| `client()` | 底层 `AsyncConnection*`（可访问 GetRemouteIp 等） |
| `text(msg)` / `binary(msg)` | 发文本/二进制消息（简化接口） |
| `text(buffer)` / `binary(buffer)` | 用 `AsyncWebSocketMessageBuffer` 发（广播友好） |
| `message(msg)` | 发送原始消息对象 |
| `ping()` / `Close(code, msg)` | 主动控制 |
| `queueIsFull()` / `canSend()` | 发送队列状态 |
| `remoteIP()` / `remotePort()` | 对端信息 |
| `keepAlivePeriod(seconds)` | 心跳周期（秒），0 表示禁用 |
| `pinfo()` | 当前帧元信息（在 WS_EVT_DATA 回调里有效） |

### 3.3 事件类型

```cpp
typedef enum {
    WS_EVT_CONNECT,     // 握手完成，client 已创建
    WS_EVT_DISCONNECT,  // 连接关闭
    WS_EVT_PONG,        // 收到 PONG（应用发起的 PING 的响应）
    WS_EVT_ERROR,       // 协议错误 / 底层异常
    WS_EVT_DATA         // 收到数据（文本/二进制/分片）
} AwsEventType;
```

**`WS_EVT_DATA` 的参数**：
```cpp
handler(server, client, WS_EVT_DATA, arg, data, len);
// arg 是 AwsFrameInfo*：当前帧的元信息
// data/len：当前帧的载荷（已解除掩码）
```

**`AwsFrameInfo` 字段**：

| 字段 | 含义 |
|---|---|
| `message_opcode` | 消息整体类型（TEXT / BINARY），分片时也保持一致 |
| `final` | 当前帧是否是消息的最后一帧 |
| `masked` | 是否启用掩码（**浏览器→服务端恒为 true**） |
| `opcode` | 当前帧 opcode（分片后续帧是 WS_CONTINUATION） |
| `num` | 当前帧在消息中的序号（从 0 开始） |
| `len` | 当前帧载荷长度 |
| `index` | 当前帧内已处理的载荷偏移 |

**分片消息的处理**：

```cpp
case WS_EVT_DATA: {
    auto* pinfo = static_cast<AwsFrameInfo*>(arg);
    if (pinfo->opcode == WS_TEXT || pinfo->opcode == WS_BINARY) {
        // 消息开始，重置累积缓冲
        my_buffer.clear();
        my_opcode = pinfo->opcode;
    }
    my_buffer.append((char*)data, len);
    if (pinfo->final) {
        // 最后一帧，完整消息就绪
        HandleMessage(my_opcode, my_buffer.data(), my_buffer.size());
    }
    break;
}
```

---

## 四、发送方式

### 4.1 发文本 / 二进制（最常用）

```cpp
ws.text(client_id, "hello");
ws.binary(client_id, data, len);

ws.textAll("broadcast");
ws.binaryAll(data, len);
```

**内部行为**：
- 构造 `AsyncWebSocketBasicMessage`（或 `MultiMessage`）
- 消息进入 `AsyncWebSocketClient::messageQueue_`
- `runQueue` 驱动 send，逐帧入 SendPool
- 帧 ACK 后推进下一帧

### 4.2 广播大消息（推荐用 buffer）

一条大消息发给 N 个客户端，如果每个客户端都独立拷贝一份载荷，内存会爆炸。
`AsyncWebSocketMessageBuffer` 用引用计数解决这个问题：

```cpp
auto* buf = ws.makeBuffer(data, size);      // 数据只拷贝一次
ws.textAll(buf);                            // 或 binaryAll(buf)
// 每个客户端拿到一个 MultiMessage，内部 (*buf)++ 引用计数
// 客户端全部发完且引用归零后，cleanBuffers() 自动回收
```

**生命周期**：`makeBuffer` 创建的 buffer 由 `AsyncWebSocket::buffers_` 列表管理，
引用计数归零时 `cleanBuffers()` 会移除并 delete。

### 4.3 发送原始消息

```cpp
auto* msg = new AsyncWebSocketBasicMessage(data, len, WS_TEXT);
ws.message(client_id, msg);
// client 接管所有权，发完自动 delete
```

### 4.4 心跳

```cpp
// 客户端每 30 秒发一次 PING
client->keepAlivePeriod(30);

// 主动 ping 所有客户端
ws.pingAll();
```

`keepAlivePeriod > 0` 时，`AsyncWebSocketClient::onPoll`（1s 一次）
会在无数据收发的情况下按周期发 PING。收到 PONG 不回调 `WS_EVT_PONG`，
只有非心跳 ping 的响应才会触发 `WS_EVT_PONG`。

---

## 五、帧解析细节

服务端接收浏览器帧，全部带掩码。`AsyncWebSocketClient::onData` 完整实现：

1. **帧头解析**（支持 7-bit / 16-bit / 64-bit 长度）
2. **掩码解除**：`data[i] ^= mask[(index + i) & 0x03]`
3. **分片重组**：连续帧根据 `message_opcode` 拼接
4. **控制帧优先**：
   - `WS_PING` → 自动回 `WS_PONG`
   - `WS_PONG` → 如果是心跳响应，静默吞掉
   - `WS_CLOSE` → 回 CLOSE 帧并关闭 TCP

**不支持**：
- 64-bit 长度（`pinfo_.len` 用 `uint32_t` 承载，超过 4GB 会拒绝）
- 扩展协议（permessage-deflate 等）

---

## 六、线程模型

| 线程 | 执行内容 |
|---|---|
| tcpip 线程 | lwIP 的 recv/sent/err/poll 回调（底层 `AsyncConnection`） |
| MyBackground | **所有用户回调** + 帧解析 + 队列推进 |
| 用户线程 | 调 `text()` / `binary()` / `Close()` 等 |

**关键**：
- `WS_EVT_*` 全部在 MyBackground 线程执行
- `client->text()` 等发送接口线程安全（进队列，不直接写 socket）
- `AsyncWebSocket::clients_` 链表由 `AsyncWebLock` 保护

---

## 七、生命周期

```
浏览器 GET /ws + Upgrade 头
    ↓
AsyncWebSocket::canHandle      （URI 匹配 + conn 类型检查）
    ↓
AsyncWebSocket::handleRequest  （发送 101 响应）
    ↓
AsyncWebSocketResponse 发完 101 后
    ↓
new AsyncWebSocketClient       （接管底层 conn）
    ↓
ws.addClient(client) + handleEvent(WS_EVT_CONNECT)
    ↓
… 运行期：收发数据 …
    ↓
TCP 断开 / Close()
    ↓
AsyncConnection::OnRelease → client 析构
    ↓
ws.cleanClient(client) + handleEvent(WS_EVT_DISCONNECT)
```

**契约**：
- `AsyncWebSocket` 必须**长生命周期**（static / 类成员 / 全局），
  因为它被 `AsyncWebSocketClient` 持有指针，client 断开时还要回调它
- `AsyncWebSocketClient` 的生命周期由 `AsyncWebSocket` 管理，用户**不要** delete
- `WS_EVT_DISCONNECT` 触发后 `client` 即将销毁，**不要在回调外继续持有 client 指针**

---

## 八、消息队列与背压

每个客户端有独立的发送队列（`CONFIG_WS_MAX_QUEUE_MESSAGES = 32`）。

```
用户调 text/binary
    ↓
queueMessage(消息) → messageQueue_.add()
    ↓
runQueue()
    ↓
队列头部 betweenFrames() == true ？
    ↓ 是
send() → 构造帧 → Append 到 SendPool
    ↓
帧 ACK 后 → chunk cb → onFrameSent → 消息推进
```

**背压控制**：
- `queueIsFull()`：队列长度 >= 32，拒绝新消息
- `availableForWriteAll()`：所有客户端都未满 → 可安全广播

**建议**：广播前先检查：
```cpp
if (ws.availableForWriteAll()) {
    ws.textAll("update");
} else {
    // 慢速客户端存在，考虑丢弃或降级
}
```

---

## 九、PING / PONG / CLOSE 协议

### PING 帧
- 服务端主动发 → 客户端回 PONG
- 客户端主动发 → 服务端自动回 PONG（**不**触发 `WS_EVT_DATA`）
- **用途**：检测死连接 / 保活

### PONG 帧
- 服务端发起的 ping 的响应 → 静默处理（内部验证载荷匹配）
- 非心跳响应 → 触发 `WS_EVT_PONG`

### CLOSE 帧
- 载荷格式：`[2B code][可选的 UTF-8 reason]`
- 服务端收到 CLOSE → 回 CLOSE 帧 → 关闭 TCP
- 服务端主动 Close：
  ```cpp
  client->Close(1000, "normal closure");
  ```

**常用 code**：

| Code | 含义 |
|---|---|
| 1000 | 正常关闭 |
| 1001 | 服务端离开 |
| 1002 | 协议错误 |
| 1003 | 收到不支持的数据类型 |
| 1008 | 策略违规 |
| 1011 | 服务端内部错误 |

---

## 十、常见问题

### Q1: 为什么 `AsyncWebSocket` 必须是 static / 成员？

它被 `AsyncWebSocketClient` 持有指针（`client->server()`），连接关闭时
会回调 `socket_->handleEvent(WS_EVT_DISCONNECT)`。栈上对象一旦函数返回
就悬空 → 崩溃。

### Q2: 为什么浏览器发来的帧全部带掩码？

RFC 6455 规定：**客户端→服务端方向必须掩码**，服务端→客户端方向**禁止掩码**。
这是为了防止中间人缓存污染攻击。

内部自动处理：接收时解除掩码，发送时不掩码。

### Q3: `WS_EVT_DATA` 收到的是完整消息还是分片？

**是当前帧**。浏览器可能把一条大消息拆成多个 frame 发送（比如 100KB 数据
会拆成多个 ≤16KB 的 frame）。你需要按 `pinfo->final` 判断：

```cpp
pinfo->opcode == WS_TEXT / WS_BINARY  → 新消息开始
pinfo->opcode == WS_CONTINUATION     → 后续帧
pinfo->final == true                 → 最后一帧
```

### Q4: 我的消息为什么发不出去？

检查：
1. `client->queueIsFull()` 是否 true（队列满，等下一轮或丢弃）
2. `client->status()` 是否 `WS_CONNECTED`
3. `async_tcp` 的 SendPool 是否满（`CONFIG_MAX_NOCOPY_CHUNKS`）
4. 底层 TCP 是否拥塞（WiFi 信号差）

### Q5: 广播大消息内存爆了怎么办？

**用 `AsyncWebSocketMessageBuffer`**：

```cpp
// ❌ 每个客户端都拷贝一份
for (auto* c : ws.getClients()) {
    c->binary(data, 100 * 1024);     // 10 个客户端 → 1MB
}

// ✅ 共享一份（引用计数）
auto* buf = ws.makeBuffer(data, 100 * 1024);
ws.binaryAll(buf);                   // 10 个客户端 → 100KB + 引用计数
```

### Q6: 怎么处理 WebSocket 连接数上限？

默认 `CONFIG_MAX_WS_CLIENTS = 8`。可在 `AsyncWebSocketClient` 里调整。

每次 accept 需要：
- 1 个 `AsyncWebSocketClient`（~几百字节）
- 1 个底层 `AsyncConnection`（从池里 Acquire）
- 消息队列、控制队列、帧缓存

建议根据堆大小设置，通常 4-8 个连接是 ESP32 的安全区间。

### Q7: 支持 permessage-deflate 压缩吗？

**不支持**。RFC 7692 压缩需要 zlib 或类似库，会增加内存和 CPU 开销。
ESP32 上一般关掉压缩（浏览器会自动降级为不压缩）。

### Q8: 如何检测死连接？

三种方式组合：
1. **心跳**：`client->keepAlivePeriod(30)` —— 30 秒无数据就发 PING
2. **TCP 层超时**：`conn->SetRxTimeout(seconds)`（底层 TCP 层）
3. **应用层 ping**：`ws.pingAll()` 定期触发

死连接最终会通过 `WS_EVT_DISCONNECT` 通知。

---

## 十一、性能优化建议

### 11.1 控制帧用 COPY 模式（小优化，收益明显）

`AsyncWebSocketControl::send()` 现在用 no-copy（帧缓冲 malloc + chunk cb free）。
控制帧 ≤ 125 字节，改用 `TCP_WRITE_FLAG_COPY`：

```cpp
bool ok = client->Append(frame, frame_len, TCP_WRITE_FLAG_COPY);
free(frame);
```

立即拷贝后释放，SendPool 槽位不被小控制帧长期占用。

### 11.2 服务端 unmasked 帧可零拷贝（大优化）

服务端→客户端方向 **不需要掩码**，载荷可以直接引用 `data_` 不拷贝：

```cpp
// 帧头 COPY + 载荷 no-copy
SendPool::AppendPair(client,
    header, header_len, TCP_WRITE_FLAG_COPY,   // 10B 帧头
    data_ + sent_, to_send,    /*no-copy*/     // 载荷
    cb, ctx);
```

省掉一次 `malloc(frame_len)` + `memcpy(payload)`。
需要 `SendPool::AppendPair`（原子双入队，避免半帧）。

**代价**：每帧 2 个槽位，`CONFIG_MAX_NOCOPY_CHUNKS` 要相应调整。

### 11.3 分片参数调整

`AsyncWebSocketMessage::webSocketSendFrameWindow()` 当前是 4096 字节/帧。
调大 → 帧数少、send 回调少；调小 → 内存压力小、更公平。

典型负载：
- 聊天/遥测：1024 足够
- 文件/图片：4096-8192

### 11.4 禁用不需要的日志

WebSocket 帧解析路径日志很少，但 `AsyncConnection` 层（TCP 拥塞、ACK）
的 `ESP_LOGW` 在调试时会很吵。生产环境建议：

```cpp
esp_log_level_set("AsyncConnection", ESP_LOG_WARN);
esp_log_level_set("AsyncWebSocket", ESP_LOG_WARN);
```

---

## 十二、限制与不支持

| 特性 | 状态 |
|---|---|
| RFC 6455 握手 | ✅ 支持 |
| 文本/二进制帧 | ✅ 支持 |
| 分片重组 | ✅ 支持（接收方向） |
| 掩码解除 | ✅ 支持（接收方向） |
| PING / PONG | ✅ 支持 |
| CLOSE 帧 + code | ✅ 支持 |
| 心跳保活 | ✅ 支持（`keepAlivePeriod`） |
| 广播（引用计数） | ✅ 支持（`makeBuffer` + `textAll/binaryAll`） |
| permessage-deflate | ❌ 不支持 |
| 扩展协议（自定义 opcode） | ❌ 不支持 |
| 64-bit 长度帧 | ❌ 拒绝（>4GB） |
| 客户端实现 | ❌ 仅服务端 |
| HTTP/2 WebSocket | ❌ 不支持 |

---

## 十三、快速参考

| 需求 | 做法 |
|---|---|
| 创建服务端 | `static AsyncWebSocket ws("/ws"); ws.onEvent(cb); server.addHandler(&ws);` |
| 单播文本 | `ws.text(client_id, "hi")` |
| 广播文本 | `ws.textAll("update")` |
| 广播大消息 | `auto* b = ws.makeBuffer(data, len); ws.binaryAll(b);` |
| 收数据 | `WS_EVT_DATA` 里检查 `pinfo->final` 累积分片 |
| 主动心跳 | `client->keepAlivePeriod(30)` |
| 主动断开 | `client->Close(1000, "bye")` |
| 检测死连接 | 心跳 + `WS_EVT_DISCONNECT` |
| 限制连接数 | `ws.cleanupClients(8)` |
| 检查队列压力 | `ws.availableForWriteAll()` |

---

## 十四、典型使用模式

### 模式 A：状态推送（传感器数据）

```cpp
// 每 1 秒推送一次
esp_timer_create(... [](void*) {
    char buf[64];
    snprintf(buf, sizeof(buf), R"({"temp":%.1f})", ReadTemp());
    ws.textAll(buf);
}, ...);
```

### 模式 B：请求-响应（RPC）

```cpp
ws.onEvent([](auto* srv, auto* cli, auto type, void* arg, uint8_t* d, size_t n) {
    if (type == WS_EVT_DATA) {
        auto* pinfo = (AwsFrameInfo*)arg;
        if (pinfo->final && pinfo->opcode == WS_TEXT) {
            // 解析 JSON 请求，处理后回
            std::string req((char*)d, n);
            std::string resp = HandleRpc(req);
            cli->text(resp.c_str());
        }
    }
});
```

### 模式 C：日志实时推送

```cpp
// 见"ESP32 串口日志转发"章节
// esp_log_set_vprintf 拦截 → ring buffer → SSE/WS 推送给网页
```

### 模式 D：文件分块传输

```cpp
// 大文件按 4KB 分片发送
for (size_t offset = 0; offset < file_size; offset += 4096) {
    size_t n = std::min<size_t>(4096, file_size - offset);
    cli->binary(file + offset, n);
}
// 客户端根据分片顺序拼接
```