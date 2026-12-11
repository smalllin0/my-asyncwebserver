# my-asyncwebserver

v2.0 实现，直接替换了 v1.x 的 `my-asyncwebserver`（旧代码保留在 git 历史里）。

---

## 分层

```text
   业务代码（HttpHandler / WsEventHandler）
        │
   L3  会话层   HttpSession · HttpClient · WebSocketConnection · WsClient
        │        ← 方向（server / client）只在这一层
   L2  帧层     WsCodec（WsEncode / WsDecode；mask 是参数，双端共用）
        │
   L1  报文层   HttpParser · HttpSerializer · MultipartReader · HttpMessage
        │        ← 无方向，不依赖 ESP-IDF，可在宿主机单测
   L0  字节流   net::ITransport        （住在 my-asynctcp）
        │
   ┌────┴──────────────────┐
 net::ConnTransport     net::TlsTransport
 (AsyncConnection)     （TlsConnection）      ← 适配器跟着自己的组件
```

| 层 | 位置 | 依赖 ESP-IDF | 职责 |
|:-:|---|:-:|---|
| L0 | `my-asynctcp/include/ITransport.h`、`ConnTransport.h`；`my-tls/include/TlsTransport.h` | 是 | 只认 `Append/Flush/Close`，不知道对方是 TCP 还是 TLS |
| L1 | 本组件 `include/aw/Http*.h`、`src/http/` | 否 | 增量解析、序列化、multipart 拆分 |
| L2 | 本组件 `include/aw/WsCodec.h` | 否 | RFC 6455 帧编解码 |
| L3 | 本组件 `src/server/`、`src/client/` | 是 | 会话状态机、路由、响应节奏、握手 |

---

## 组件目录

```text
include/aw/          对外契约（业务代码只需要 include 这里）
  HttpTypes.h         Method / Version / BodyMode / HttpLimits / Header
  HttpMessage.h       请求与响应的纯数据体
  HttpParser.h        增量解析器（双方向，窗口零拷贝）
  HttpSerializer.h    报文头拼装
  MultipartReader.h   multipart/form-data 流式拆分（载荷零拷贝）
  WsCodec.h           WebSocket 帧编解码
  HttpResponse.h      BasicResponse / StreamResponse / FileResponse / UpgradeResponse
  HttpRequest.h       交给业务回调的请求视图
  HttpHandler.h       路由基类
  HttpServer.h        HTTP 服务端
  WebSocket.h         WebSocketServer / WebSocketConnection
  HttpClient.h        HTTP 客户端
  WsClient.h          WebSocket 客户端
src/                  内部实现，含不外露的头（HttpSession.h / Handshake.h）
```

---

## 使用指南

按"从零到跑通"的顺序写。每一段都给出**完整的代码上下文**（放哪个文件、什么时候调用），以及**怎么验证**。第一次用建议从上往下走一遍。

### 三件必须知道的事

**1. 组件依赖。** 在你自己的组件 `CMakeLists.txt` 里加上依赖，否则链接期报 undefined reference：

```cmake
idf_component_register(
    SRCS "your_app.cc"
    REQUIRES my-asyncwebserver   # 内部已经带上 my-asynctcp / my-tls，不用重复写
)
```

**2. 头文件都在 `aw/` 下。** 业务代码只需要 include 这一层：

| 你要做什么 | include |
|---|---|
| 起 HTTP / HTTPS 服务、注册路由 | `#include "aw/HttpServer.h"` |
| 收 POST body / 文件上传 | `#include "aw/HttpHandler.h"`（回调类型定义在这里） |
| WebSocket 服务端 | `#include "aw/WebSocket.h"` |
| HTTP 客户端 | `#include "aw/HttpClient.h"` |
| WebSocket 客户端 | `#include "aw/WsClient.h"` |

**3. 所有回调都在 `MyBackground` 单线程上跑。** 这是本组件最重要的约定：

- 路由 lambda、`OnEvent`、body/上传回调全都在这个线程执行；
  - 回调里**不要阻塞**，业务代码不应当使用 `vTaskDelay`（如果需要延迟应当使用定时器调度新的`bg task`的方式完成）、同步写 Flash/SD 卡等较慢IO操作，应当分块进行（同样也是通过`bg task`），防止其他在`bg`上运行的任务延迟较大（[`my-background组件是一个后台任务组件，专为解决非实时小任务的栈消耗、任务创建而创建`](https://components.espressif.com/components/smallin/my-background)）；
- 要从别的线程触发发送，把数据交给这个线程，不要直接碰 `WebSocketConnection`；
- `HttpServer` 对象本身要活得比所有回调久——**不要在函数里创建局部 server 然后返回**。

另外，服务器要能监听，得先让设备连上 WiFi（这一步由 [`my-wifi`](https://components.espressif.com/components/smallin/my-wifi) 或你自己的代码负责，本组件不管联网）。

---

### 示例1：一个能 ping 通的最小服务

先不接静态文件、不接 body，只回一个字符串。把这段放进 `app_main()` 或你的初始化函数：

```cpp
#include "aw/HttpServer.h"

// 关键：server 必须是长生命周期对象。全局、静态成员、或 new 出来都行；
// 不能是局部自动变量（函数返回就析构，监听也没了）。
static aw::HttpServer* g_server = nullptr;

void StartMyServer()
{
    if (g_server) return;                      // 防重复启动

    g_server = new aw::HttpServer(80);         // 80 端口；构造时不建 socket

    g_server->On("/", [](aw::HttpRequest& req) {
        req.Send(200, "text/plain", "hello");  // 回一个响应，必须做
    });

    g_server->Begin();                         // 所有路由注册完再启动监听
}
```

编译烧录后验证：

```bash
curl http://<设备IP>/
# 应输出：hello
```

如果连不上，先确认三件事：WiFi 拿到 IP 了、`Begin()` 被调用了、日志里出现`HTTP 服务已启动`。串口若刷 `会话池满，拒绝连接`，说明并发超过`MY_AW_MAX_CONNECTIONS`（默认 16），要和 lwIP 的 `CONFIG_LWIP_MAX_SOCKETS` 同量级。

**为什么必须 `req.Send()`？** `OnMessageDone()` 结尾有兜底：如果走到响应阶段还没人发过响应（`!ResponseStarted()`），框架自动回一个 404。所以每个请求至少会有一个响应，但你想要的内容得自己 Send。

请求从左到右走的路径（**后面所有功能都挂在这条链上**）：

```text
TCP 字节 → HttpSession → HttpParser 解析
   ├─ 头齐(kHeadDone) → OnHead()：匹配路由、鉴权、body 上限
   ├─ body 到(kBodyChunk) → 你的 body/上传回调（如果注册了）
   └─ 报文齐(kDone) → OnMessageDone() → 你的路由 lambda → req.Send()
        → HttpResponse → TCP ACK → drain → ResponseDone → 复用或还槽
```

---

### 示例2：路由怎么匹配

`On()` 有四个重载，按需要选：

```cpp
// 1) 任意 HTTP 方法都能进（内部补 kMaskAny）
server.On("/ping", [](aw::HttpRequest& req) {
    req.Send(200, "text/plain", "pong");
});

// 2) 限定方法：位掩码可以组合， aw::kMaskGet | aw::kMaskPost
server.On("/api/led", aw::kMaskPost, [](aw::HttpRequest& req) {
    req.Send(200, "application/json",
             req.arg("on") == "1" ? R"({"led":true})" : R"({"led":false})");
});

// 3) 带上传回调
server.On("/upload", aw::kMaskPost, fn, upload_fn);

// 4) 带上传 + body 回调
server.On("/upload", aw::kMaskPost, fn, upload_fn, body_fn);
```

路径匹配规则（`CallbackHandler::CanHandle`）：

- 完全相等 → 命中：`/api` 匹配 `/api`；
- **目录式前缀** → 命中：`/api` 也匹配 `/api/xxx`（要求 `/api` 后面紧跟 `/`）；
- `/api/*` 是前缀匹配，`/*.css` 是后缀匹配；
- 不匹配时落到 `OnNotFound()` 注册的回调。

取参数：

```cpp
req.arg("on")        // query 串或表单里的参数；没有则返回空串
req.hasArg("on")     // 是否存在
req.header("Host")   // 请求头
req.url()            // 原始 URL
req.method()         // Method 枚举
```

验证：

```bash
curl -X POST 'http://<设备IP>/api/led?on=1'   # → {"led":true}
curl -X GET  'http://<设备IP>/api/led?on=1'   # → 404（方法不匹配）
```

> **最常踩的坑：** `On()` 的第一个参数是 `const char*` 路径，**必须非空**；主回调 `fn` 也不能是 `nullptr`——`CanHandle()` 第一句就是`if (!on_request_ || uri_.empty()) return false;`，传空会让整条路由失效。如果你只是想收 body、不需要主回调逻辑，给一个空 lambda `[](aw::HttpRequest&){}`。

---

### 示例3：响应的几种方式

```cpp
// 1) 字符串：最常用
req.Send(200, "text/plain", "ok");
req.Send(200, "application/json", R"({"ok":true})");

// 2) 常量区 / flash 资源（nocopy，但数据必须在响应结束前一直有效）
req.SendStatic(200, "text/html; charset=utf-8", html_start, html_len, "gzip");

// 3) 文件
req.SendFile("/littlefs/page.html", "text/html");

// 4) 分块生成（body 很大或边算边发）；filler 返回本次填入的字节数，0 = 结束
req.SendChunked("text/plain", [](uint8_t* buf, size_t cap, size_t offset) -> size_t {
    if (offset >= 1024) return 0;                    // 写完 1 KB 收尾
    size_t n = std::min(cap, size_t(1024 - offset));
    memset(buf, 'a', n);
    return n;
});

// 5) 跳转
req.Redirect("/");                 // 302；第二参数可指定状态码

// 6) 完全自定义响应对象：Send 之后所有权归框架，不要自己 delete
auto* r = new aw::BasicResponse(200, "text/plain", "custom");
r->AddHeader("X-Foo", "bar");
req.Send(r);
```

一个响应**只能 Send 一次**：重复 Send 会被 `ResponseStarted()` 护栏丢掉。所以"先回 200 再在 body 回调里改 400"这种写法不生效。

---

### 示例4：静态文件目录

把 littlefs 挂到 URL 前缀下：

```cpp
server.ServeStatic("/", "/littlefs", "max-age=86400");
```

- 第一参数 `uri` 是 **URL 前缀**，第二参数 `root` 是**文件系统根路径**，不是一回事；
- `GET /style.css` → 找 `/littlefs/style.css`；
- `GET /` → 找 `/littlefs/index.html`；
- 找不到同名文件时会自动试 `文件名 + ".gz"`；
- 第三参数是 `Cache-Control` 的值，传了才会顺带发 `ETag`。

验证：

```bash
curl -I http://<设备IP>/style.css     # 看 Content-Type / Cache-Control / ETag
```

> **静态缓存的两个前提。** `If-Modified-Since` 比对只在 `SetLastModified()` 设过值时才生效；`ETag` 要 `cache_control_` 非空才发（`ServeStatic()` 第三参数或`.SetCacheControl()` 都行），且它的值只是文件大小的十进制字符串（`std::to_string(st_size)`），**不是内容哈希**。只有 `.gz` 回退是默认自动的。

要让上面的 304 真的生效，补一句：

```cpp
server.ServeStatic("/", "/littlefs", "max-age=86400").SetLastModified("Thu, 10 Dec 2026 00:00:00 GMT");
```

---

### 示例5：HTTPS

```cpp
// 必须在 Begin() 之前
if (!g_server->EnableTls()) {        	// 无参 = 用组件内置证书，开发够用
    								 // 生产环境请用 EnableTls(0, cert_pem, key_pem) 传自己的 PEM 字符串
}
g_server->Begin();
```

- 第一个参数是 TLS 发送缓冲容量（`tx_capacity`），0 = 默认值（详见[my-tls组件](https://components.espressif.com/components/smallin/my-tls)）。
- `cert_pem` / `key_pem` 是 **PEM 格式字符串**（从文件系统读出或编译期嵌入），**不是文件路径**。
- 必须在 `Begin()` 之前调用：`Begin()` 时 transport 工厂就定下来了。
- `EnableTls()` 只换 L0 的 transport，上面所有路由代码一行不用改——这就是"方向只出现一次"。

验证：

```bash
curl -k https://<设备IP>/       # -k 跳过自签证书校验
```

> 配网场景注意：手机/Windows 的 Captive Portal 探测走明文 HTTP，只起 443 会导致系统判定"已连接但无网络"、不弹登录页；linux的（只验证了Arch，NetworkManager）走HTTPS。所以可能需要 **80 明文 + 443 TLS 两个 server 并存**，[my-wifi组件](https://components.espressif.com/components/smallin/my-wifi) 就是这么做的。

---

### 示例6：WebSocket 服务端

```cpp
#include "aw/WebSocket.h"

// 必须用 new：server 析构时会 delete 所有 AddHandler 传进来的对象，
// 传栈对象 &ws 会导致对栈内存执行 delete。
auto* ws = new aw::WebSocketServer("/ws");

ws->OnEvent([ws](aw::WebSocketConnection& conn, aw::WsEvent ev,
                 const uint8_t* data, size_t len) {
    switch (ev) {
    case aw::WsEvent::kOpen:
        conn.SendText("welcome");       // 发给这一条连接
        break;
    case aw::WsEvent::kText: {
        std::string msg(reinterpret_cast<const char*>(data), len);  // 要留就拷一份
        conn.SendText(msg);       // 发给这一条
        ws->TextAll(msg);         // 或广播给所有连接（捕获上面的 ws）
        break;
    }
    case aw::WsEvent::kClose:
        break;
    default:
        break;
    }
});

server.AddHandler(ws);   // 接管所有权；不要重复 Add，也不要再自己 delete
```

- `OnEvent` 是**所有连接共用**的回调；`conn` 是触发事件的那条连接。
- `data / len` 只在本次回调内有效，要留必须自己拷一份。
- 服务端收到的帧**带掩码**，`WsDecode` 会解到复用缓冲里，所以每字节至少一次异或。
- `/ws` 在 TLS 连接上同样可用，不像旧版会被 `CanHandle` 拒掉。

验证（命令行没有 ws 客户端的话，用浏览器 F12 控制台）：

```javascript
const s = new WebSocket('ws://<设备IP>/ws');
s.onmessage = e => console.log(e.data);
s.onopen = () => s.send('hello');
```

---

### 示例7：HTTP 客户端（发出请求）

客户端和服务端是两套对象。`HttpClient` **不碰 socket**——建链由 `my-asynctcp` 的`AsyncClient`（TLS 再叠 `TlsClientStage`）完成后，把 `ITransport*` 交给它：

```cpp
#include "aw/HttpClient.h"
#include "ITransport.h"          // net::ITransport，来自 my-asynctcp

// transport 由用户代码产生，整个过程把它交给 HttpClient 管（owns=true）
aw::HttpClient http(tls_transport, /*owns=*/true);

http.SetRxTimeout(10);                        // 默认就是 10s；不要设 0（永不超时）
http.SetHeader("Accept", "application/json"); // 之后每条请求都带

http.Get("example.com", "/api/state", [](bool ok, const aw::HttpClient::Response& r) {
    if (!ok || r.status != 200) {
        printf("request failed: ok=%d status=%d\n", ok, r.status);
        return;
    }
    printf("body=%s\n", r.body.c_str());
});
```

- `Begin()` 只是"抢到发送资格"（`busy_` 原子交换），**不发任何字节**；写出在 `Send()` 里。抢不到资格时直接 `cb(false, Response{})`，**不排队**。
- `Get/Post` 自动填 `Host`、`Content-Type`、`Content-Length`；`Request(const HttpMessage&, cb)` 完全自定义。
- `Response` 字段：`status / reason / headers / body / truncated / keep_alive`；查头用 `FindHeader()` / `HeaderValue()`；`truncated=true` 表示 body 超 `limits().max_aggregate` 被截断。
- 回调里的 `r` 是**局部副本**（`Finish()` 里 `std::move` 出成员再交付），返回后失效，但可以在回调里直接发下一条。

连续请求前先看连接还能不能用：

```cpp
if (http.Reusable()) http.Post("api.example.com", "/v1/ping", "application/json", "{}", cb);
else                 /* 换一条 transport，重开一个 HttpClient */;
```

三个必记的坑：

- `SetRxTimeout(0)` = 放弃超时。底层默认 0，服务端不回包会永久挂起，连 `ClosedCallback` 都等不到。
- `Abort()` 不看 `busy_`：请求已结束、连接还挂在 keep-alive 上时调用也生效。
- 客户端**一次只能跑一个请求**，`Busy()` 为 true 时再调会立刻失败。要串行发多条就在上一条的回调里发，或自己排队。

---

### 示例8：WebSocket 客户端

```cpp
#include "aw/WsClient.h"

aw::WsClient ws(tls_transport, "example.com", "/ws");   // ITransport* + host + path

ws.OnEvent([](aw::WsClient& c, aw::WsClientEvent ev, const uint8_t*, size_t) {
    if (ev == aw::WsClientEvent::kOpen) c.SendText("hi");   // 参数是客户端自己
});

ws.Start();   // 异步握手，不阻塞；结果通过 kOpen / kError 回来
```

- `Start()` 是**异步**的，返回后立即握手；`SendText()` 必须等 `kOpen`，不要在 `Start()` 下一行就发。
- `host` 写进 `Host` 头并参与握手校验。
- 客户端收到的帧**不带掩码**，单帧消息**直接把指针交给回调，零拷贝**；`data` 只在本次回调内有效（和服务端 `OnBody` 同一契约）。

---

### 示例9：收 POST body / 文件上传

先看工程里的真实例子（`my-wifi/src/server.cc` 的 `/submit`），它演示了最稳妥的写法——**主回调留空，在 body 回调里收齐后再决定回什么**：

```cpp
static std::string g_json_buf;   // 跨分片累积；业务自己持有

server.On("/submit", aw::kMaskPost,
    [](aw::HttpRequest&) {},        // 主回调留空：让路由匹配，但不抢响应
    nullptr,                        // 不走 multipart，走普通 body
    [](aw::HttpRequest& req, const uint8_t* data, size_t len,
       uint64_t index, uint64_t total) {
        // data 指向 pbuf/TLS 明文缓冲，没有 NUL 结尾，只在本次回调内有效
        if (total > 1024) {                    // 超大 body：只在首片回一次错
            if (index == 0) req.Send(400, "text/plain", "Payload too large");
            return;
        }
        if (index == 0) g_json_buf.clear();
        g_json_buf.append(reinterpret_cast<const char*>(data), len);
        if (index + len < total) return;        // 还没收齐

        // 收齐了：g_json_buf 是自己的副本，可以安全当 C 串用
        auto* json = cJSON_Parse(g_json_buf.c_str());
        req.Send(json ? 200 : 400, "application/json",
                 json ? R"({"ok":true})" : R"({"ok":false})");
        if (json) cJSON_Delete(json);
    })
    .SetMaxBody(2 * 1024 * 1024);              // 这条路由放宽到 2 MB
```

要点：

- 五参数 `On()` = `fn`（主回调）、`up`（上传回调）、`body`（body 回调）。`up` 处理 **multipart**（带 filename），`body` 处理**普通 body**（JSON/二进制）；两者通常二选一。
- `index` 是已交付字节偏移（64 位，避免 4 GiB 回绕），`total` 是总长度。
- `data` 没有 NUL 结尾，**绝对不能直接喂给 `%s` / `cJSON_Parse`**，必须自己拷进 `std::string`。
- 主回调不能传 `nullptr`（路由会失效），留空 lambda 即可。
- 响应由 **body 回调**发：主回调若抢先 `Send(200)`，body 回调里想回 400 就会被"已有响应"护栏挡掉。

上限规则：

- `MaxBody() == 0`（默认）沿用全局 `max_body`；超限在**读头后**直接 413，一个字节都不收。
- `SetMaxBody(n)` 只对声明了流式回调（`OnBody` / `OnUpload`）的路由生效。
- `kBodyUnlimited` 表示不设总量上限；chunked 也走同一上限。
- 总长度已知且超限时仍然前置 413（省流量），不会"先收满上限再断"。

验证：

```bash
curl -X POST -H 'Content-Type: application/json' \
     -d '{"ssid":"test","password":"12345678"}' \
     http://<设备IP>/submit
```

**零拷贝边界**：`OnBody` 的 `data` 与 `OnUpload` 的分片 `data` 都直接指向pbuf / TLS 明文缓冲，只在本次回调内有效；要留就自己拷。multipart 同理：`MultipartReader` 只在 boundary 跨段时拷几十字节探针、段头块攒一份，**文件载荷从不复制**。

## 迁移对照

| 旧实现（v1.x） | 新实现（v2.0） |
|---|---|
| `AsyncWebServer server(port)` | `aw::HttpServer server(port)` |
| `server.on("/x", HTTP_GET, fn)` | `server.On("/x", aw::kMaskGet, fn)` |
| `AsyncWebServerRequest* req` | `aw::HttpRequest& req`（**引用，不是指针**） |
| `req->url()` / `req->arg("k")` | `req.url()` / `req.arg("k")` |
| `req->send(200, "text/plain", "hi")` | `req.Send(200, "text/plain", "hi")` |
| `req->send_P(...)` | `req.SendBuffer(...)` |
| `AsyncWebServerResponse* r = new AsyncBasicResponse(...)` | `BasicResponse` / `StreamResponse` / `FileResponse`，`req.Send(r)` 后所有权归框架 |
| `AsyncWebSocket ws("/ws")` | `aw::WebSocketServer ws("/ws")` |
| `ws.onEvent(fn)` | `ws.OnEvent(fn)` |
| `ws.textAll(msg)` | `ws.TextAll(msg)` / `ws.Broadcast(msg)` |
| `server.serveStatic(...)` | `server.ServeStatic(...)`（签名一致） |
| `request->client()->remoteIP()` | `req.peerIp()`（返回网络字节序 `uint32_t`） |
| — | 新增 `aw::HttpClient` / `aw::WsClient` |

---

## Kconfig

`idf.py menuconfig → my-asyncwebserver`

| 配置 | 默认 | 作用 |
|---|:-:|---|
| `MY_AW_MAX_CONNECTIONS` | 16 个 | 会话槽容量 = 并发 TCP 连接数上限（一个槽从 accept 占到响应收尾） |
| `MY_AW_MAX_HEAD_KB` | 4 KB | 请求行 + 全部头 + 空行总长，超出 → 431 |
| `MY_AW_MAX_LINE_KB` | 1 KB | 单个头字段行长度，超出 → 400 |
| `MY_AW_MAX_HEADERS` | 40 个 | 头字段数量，超出 → 431 |
| `MY_AW_MAX_BODY_MB` | 1 MB | 普通路由的请求体上限，超出 → 413 |
| `MY_AW_RX_WINDOW_KB` | 64 KB | 解析器未消费字节上限，与文件大小无关 |
| `MY_AW_MAX_AGGREGATE_BODY_KB` | 16 KB | 超过就不整块聚合，只能走 `OnBody` 流式消费 |
| `MY_AW_WS_QUEUE` | 8 帧 | 单个 WS 连接待发队列深度 |
| `MY_AW_WS_MAX_MESSAGE_KB` | 16 KB | 单条 WS 消息上限，超出 → 1009 关闭 |
| `MY_AW_WS_FRAME_KB` | 4 KB | 单帧载荷上限，超出自动分片 |

字节类的上限在 Kconfig 里按 **KB / MB** 填（1 KB = 1024 字节），源码里由`include/aw/HttpTypes.h` 的 `kDefaultMax*` 与两个 WS 源文件换算成字节；`HttpLimits` 只是默认值，运行时仍可用 `server.Limits()` 逐项覆盖。

`MY_AW_MAX_BODY_MB` 只约束"收多少"，**不占内存**；真正决定堆占用的是`MY_AW_MAX_AGGREGATE_BODY_KB`（聚合上限）与 `MY_AW_RX_WINDOW_KB`（未消费缓冲上限）。

`MY_AW_MAX_CONNECTIONS` 须与 lwIP 的 `CONFIG_LWIP_MAX_SOCKETS` 同量级（后者还要留出 listen fd 与客户端 socket）。两者不匹配时，多出来的连接会在 accept 后立刻被`close`，客户端看到的是 `Connection reset` / `Empty reply`，而串口只有一句`会话池满，拒绝连接`。压测（`wget` 每个请求一条新连接）时这一点尤其明显。

池满时的日志会列出每个槽的 `in_use / conn / resp / ws`：`resp=1` 排在`in_use=1` 说明响应发不完（发送路径卡住），`conn=0` 说明槽已还、连接仍在关。没有这四个字段，"池满"到底是哪一种只能猜。

### 大文件上传：按路由放宽，而不是调全局值

`Content-Length` 是 64 位的，GB 级长度能原样解析；收不收由路由决定：

```cpp
#include "aw/HttpServer.h"

server.On("/upload", aw::kMaskPut,
          [](aw::HttpRequest& req) {            // 主回调：收完 body 后给响应
              req.Send(200, "text/plain", "OK");
          },
          nullptr,                              // up：不走 multipart，走普通 body
          [](aw::HttpRequest& req, const uint8_t* data, size_t len,
             uint64_t index, uint64_t total) {
              // 边收边写：这里的 data 只在下一次回调前有效
              sink.Write(data, len);
          })
      .SetMaxBody(aw::kBodyUnlimited);          // 或 2ull << 30 这种显式上限
```

这是五参数 `On()` 重载：`fn`（主回调）、`up`（上传回调）、`body`（body 回调）。这里 `up=nullptr`、`body` 有实现，所以走普通 body 流式；要处理带 filename 的 multipart 上传，就传 `up` 而不是 `body`。流式回调的参数：

- `data / len`：本次数据块，只在本次回调内有效，要留必须自己拷。
- `index`：已交付字节偏移（64 位，避免 4 GiB 回绕）；`total`：总长度。

> **注意：主回调给空 lambda 会收到 404。** `OnMessageDone()` 结尾有兜底——`if (!req_.ResponseStarted()) req_.Send(404, ...)`。所以示例里主回调要显式 `Send(200, ...)`，否则文件数据虽然写进去了，客户端拿到的状态码却是 404。
>
> 另外 `HTTP_PUT` 在 `HttpTypes.h` 里确实有（`constexpr uint8_t HTTP_PUT = kMaskPut`，并 `using aw::HTTP_PUT` 提到全局），所以旧写法能编译；新代码推荐统一用 `aw::kMaskPut`。

- `MaxBody() == 0`（默认）沿用全局 `max_body`；超限在**读头后**直接 413，一个字节都不收
- `SetMaxBody(n)` 只对声明了流式回调（`OnBody` / `OnUpload`）的路由生效
- `kBodyUnlimited` 表示不设总量上限；chunked 也走同一上限
- 总长度已知且超限时仍然前置 413（省流量），不会"先收满上限再断"

**零拷贝边界**：`OnBody` 的 `data` 与 `OnUpload` 的分片 `data` 都是**直接指向pbuf / TLS 明文缓冲**的（不再经解析器中转），所以只能在本次回调内使用；要留就自己拷。multipart 上传同理：`MultipartReader` 只在 boundary 跨段时拷几十字节探针、段头块（`Content-Disposition` 那几十上百字节）攒一份，**文件载荷从不复制**。

WebSocket 的接收侧遵循同一套两区模型，但拷贝下限不同：服务端收到的帧**一律带掩码**，`WsDecode` 交出的就是未解掩码的原始字节，所以每字节至少要异或一次（写进复用的 `payload_buf_`，不再每消息 malloc）；客户端收到的帧不带掩码，单帧消息**直接把指针交给回调，零拷贝**。两者都不再"先全量 append 再解析"：整帧落在本次 `Feed` 内时直接在入参上解码，只有跨段的半帧才进 `in_buf_`。回调里的 `data` 与 `OnBody` 一样，只在本次回调内有效。

发送侧另有一条**缓冲寿命**约束：`ITransport::Append` 只是把 `{指针,len}` 登记进发送池，真正的复制发生在随后的 `Flush` → `tcp_write(COPY)`，所以帧缓冲必须活到该块被 ACK 结算。WebSocket 因此用 `kTxSlots`（3 个）发送槽轮转：槽只在`AppendDone` 回调里归还，槽用完就停发、等确认再续。**不要**改回"两块缓冲 swap"——一条消息超过 2 帧（默认 4KB/帧，即 >8KB）时第 3 帧会覆写第 1 帧仍在被引用的内存，帧长全对、载荷整段串位，而且对端解帧不报错。


## 线程模型

与旧组件一致：**所有会话、WS 事件都在 `MyBackground` 线程上跑**。`SessionPool` / `DefaultHeaders` 是 Meyers 单例，没有加锁，依赖这条契约。业务回调里不要阻塞，也不要在别的线程直接碰 `WebSocketConnection`。

## 使用限制

- 请求体默认只聚合 16 KiB；更大的 body 要流式处理。已注册的具名路由用`server.On(..., up, body)` 传 `BodyFn` / `UploadFn`；`server.OnRequestBody()` /
  `OnFileUpload()` 只作用于**未匹配到任何具名路由**的兜底处理器。
- 大文件上传请用 `server.On(...).SetMaxBody(...)` 给单个路由放宽，不要调全局`MY_AW_MAX_BODY_MB`：后者是所有端点共用的拒收阈值，放宽它等于让任意请求都能把设备拖在一条连接上。
- 流式回调在 `MyBackground` 单线程里执行，**不要在里面做慢 I/O**（写 SD 卡、擦 Flash）：整条会话队列都会排在它后面;如果非要做，应当按分块的思路每次写一小块（尽量让一个task不要占用太多CPU），或者使用单独的任务进行（大容量写入可能使用bg 的 task要更好——少了很多任务切换开销）。
- 不支持 HTTP/2、不支持 `CONNECT`、不支持多 range。
- 客户端一次只能跑一个请求（`Busy()` 为 true 时再调会立刻回调失败，不排队）。连接复用（keep-alive）本类已经自动维持，但没有"请求排队"能力 —— 要串行发多条就在上一条的回调里发，或者自己排一个队列。
- 尚未在真实硬件上跑过端到端冒烟。

