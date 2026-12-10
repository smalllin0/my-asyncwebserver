#include "aw/HttpClient.h"

#include <cstdio>
#include <utility>

#include "aw/HttpSerializer.h"
#include "esp_log.h"

#define TAG "AW-HTTPC"

namespace aw {

    // ============================================================
    // Response
    // ============================================================

    /// @brief 在响应中查询某个头
    const std::string* HttpClient::Response::FindHeader(const char* name) const 
    {
        for (const auto& h : headers) {
            if (IEquals(h.name, name)) return &h.value;
        }
        return nullptr;
    }

    /// @brief 在响应中查询某个头的值
    const std::string& HttpClient::Response::HeaderValue(const char* name) const {
        static const std::string kEmpty;
        const std::string* v = FindHeader(name);
        return v ? *v : kEmpty;
    }

    // ============================================================
    // 构造 / 析构
    // ============================================================

    HttpClient::HttpClient(ITransport* transport, bool owns_transport)
        : transport_(transport)
        , owns_(owns_transport)
    {
        parser_.Init(Direction::kResponse, limits_);
        if (transport_) transport_->SetRxTimeout(rx_timeout_s_);
    }

    HttpClient::~HttpClient() 
    {
        // 顺序：摘回调 → 半关闭 → 销毁包装。
        CleanupCallbacks();
        CloseTransport();
        if (owns_ && transport_) delete transport_;
        transport_ = nullptr;
    }

    // ============================================================
    // 配置
    // ============================================================

    void HttpClient::SetLimits(const HttpLimits& limits) 
    {
        limits_ = limits;
        parser_.Init(Direction::kResponse, limits_);
    }

    void HttpClient::SetHeader(std::string name, std::string value) 
    {
        extra_headers_.push_back({std::move(name), std::move(value)});
    }

    // ============================================================
    // 内部：状态检查 / 清理
    // ============================================================

    /// @brief 获取发送资格
    bool HttpClient::Begin() 
    {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire) ||
            !reusable_.load(std::memory_order_acquire)) {
            return false;
        }
        // exchange 而不是 load+set：两个线程同时 Get 时只有一个能进来
        return !busy_.exchange(true, std::memory_order_acq_rel);
    }

    /// @brief 摘回调；底层已回收时**一个字段都不碰**
    void HttpClient::CleanupCallbacks() {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire)) return;
        transport_->DataCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
    }

    /// @brief 关闭底层传输
    void HttpClient::CloseTransport() 
    {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire)) return;
        transport_->Close();
    }

    /// @brief 判断是否能够支持重用
    bool HttpClient::Reusable() const 
    {
        return reusable_.load(std::memory_order_acquire) &&
            !transport_dead_.load(std::memory_order_acquire) && transport_ != nullptr;
    }

    /// @brief 清空响应
    void HttpClient::ResetResponse() 
    {
        response_.status     = 0;
        response_.reason.clear();
        response_.headers.clear();
        response_.body.clear();
        response_.truncated  = false;
        response_.keep_alive = true;
    }

    // ============================================================
    // 组请求
    // ============================================================

    /// @brief 填起始行（复用 request_ 的槽位容量）
    void HttpClient::PrepareRequest(Method m, const std::string& target) 
    {
        request_.Clear();
        request_.is_request = true;
        request_.method     = m;
        request_.target     = target.empty() ? "/" : target;

        // 刻意不调 ParseTarget()：BuildRequestHead 优先发 target 原文，path/query
        // 只在 target 为空时才被读到。
    }

    /// @brief 通过Get方法发送请求
    void HttpClient::Get(const std::string& host, const std::string& path, Callback cb) 
    {
        if (!Begin()) {
            if (cb) cb(false, Response{});
            return;
        }

        PrepareRequest(Method::kGet, path);
        // @perf 走零分配重载：槽位 capacity 够时连头名字都不拷贝
        request_.AddHeader("Host", 4, host.data(), host.size());
        Send(std::move(cb));
    }

    /// @brief 通过Post方法发送请求
    void HttpClient::Post(const std::string& host, const std::string& path,
                        const std::string& content_type, const std::string& body,
                        Callback cb) 
    {
        if (!Begin()) {
            if (cb) cb(false, Response{});
            return;
        }

        PrepareRequest(Method::kPost, path);
        request_.AddHeader("Host", 4, host.data(), host.size());
        request_.AddHeader("Content-Type", 12, content_type.data(), content_type.size());

        // @perf Content-Length 用栈缓冲：std::to_string 每次都是一次堆分配
        char      lenbuf[24];
        const int n = std::snprintf(lenbuf, sizeof(lenbuf), "%u",
                                    static_cast<unsigned>(body.size()));
        if (n > 0) {
            request_.AddHeader("Content-Length", 14, lenbuf, static_cast<size_t>(n));
        }

        request_.body = body;
        Send(std::move(cb));
    }


    void HttpClient::Request(const HttpMessage& req, Callback cb) {
        if (!Begin()) {
            if (cb) cb(false, Response{});
            return;
        }

        request_.Clear();
        request_.is_request = true;
        request_.method     = req.method;
        request_.target     = req.target;
        if (req.target.empty()) {
            request_.path  = req.path;
            request_.query = req.query;
        }
        request_.content_length = req.content_length;
        request_.body_mode      = req.body_mode;
        request_.body           = req.body;

        // @perf 只拷有效区间：req.headers 里超出 HeaderCount() 的是上个报文残留的
        //       槽位，整份赋值会把它们一起搬过来，还会把 request_ 的槽位顶大。
        for (size_t i = 0; i < req.HeaderCount(); ++i) {
            const Header& h = req.HeaderAt(i);
            request_.AddHeader(h.name.data(), h.name.size(), h.value.data(), h.value.size());
        }

        Send(std::move(cb));
    }

    // ============================================================
    // 发送
    // ============================================================

    /// @brief 通过底层发送数据
    bool HttpClient::AppendData(const void* data, size_t len) {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire)) return false;

        // kWriteCopy = TCP_WRITE_FLAG_COPY（见 ITransport.h 的静态断言）：
        // 底层会拷一份，所以 head_ / request_.body 在返回后可以立刻复用。
        // 早先这个枚举值写反过，等于告诉底层"别拷、后面还有" —— 传进去的临时
        // 缓冲一析构，队列里就是悬空指针。
        if (!transport_->Append(data, len, net::kWriteCopy)) return false;

        // 纯 kWriteCopy（不带 kWriteMore）= "就这一份，推吧"：底层（明文与 TLS 适配器
        // 都已统一）会当场 Flush 一次。这里再调一次是兜底，发送池已空时返回 0，无副作用。
        transport_->Flush();
        return true;
    }

    /// @brief 发送请求
    void HttpClient::Send(Callback cb) {
        ResetResponse();
        callback_ = std::move(cb);

        // 响应体只在这里存一份：关掉解析器的聚合。
        // 旧实现两边各存一份 —— 16KB 的响应多一次完整拷贝 + 16KB 常驻，
        // 而解析器里那份从头到尾没人读。
        parser_.Init(Direction::kResponse, limits_);
        parser_.SetAggregate(false);

        transport_->DataCallback(&HttpClient::DataThunk, this);
        transport_->ClosedCallback(&HttpClient::ClosedThunk, this);

        // 头写进复用缓冲：keep-alive 稳态下这里零分配
        head_.clear();
        AppendRequestHead(head_, request_, /*keep_alive=*/true, extra_headers_);

        // 头与体分两次追加：大 body 不再整份拷进临时串。
        if (!AppendData(head_.data(), head_.size())) {
            Finish(false);
            return;
        }
        if (!request_.body.empty() &&
            !AppendData(request_.body.data(), request_.body.size())) {
            Finish(false);
            return;
        }
    }

    // ============================================================
    // 接收
    // ============================================================

    /// @brief 数据接收回调
    void HttpClient::OnData(const uint8_t* data, size_t len) 
    {
        if (!busy_.load(std::memory_order_acquire)) return;
        Drive(parser_.Feed(data, len));
        // 同 HttpSession：窗口指向传输层缓冲，回调返回前要把未解析字节转成自有。
        // 这里通常一个字节都没有（一条响应吃完才收尾），只是防御管线化的脏响应。
        parser_.KeepLeftover();
    }

    /// @brief 分发解析结果
    void HttpClient::Drive(HttpParser::Result r) 
    {
        for (;;) {
            switch (r) {
                case HttpParser::Result::kNeedMore:
                    return;

                case HttpParser::Result::kHeadDone: {
                    HttpMessage& msg = parser_.Message();
                    response_.status  = msg.status;
                    response_.reason  = msg.reason;
                    // 解析器的 PostProcessHead 已经从 Connection 头推出了这个
                    response_.keep_alive = msg.keep_alive;
                    response_.headers.assign(msg.headers.begin(),
                                            msg.headers.begin() +
                                                static_cast<std::ptrdiff_t>(msg.HeaderCount()));
                    r = parser_.Resume();
                    break;
                }

                case HttpParser::Result::kBodyChunk: {
                    const size_t n = parser_.ChunkLen();
                    if (response_.body.size() + n <= limits_.max_aggregate) {
                        response_.body.append(reinterpret_cast<const char*>(parser_.ChunkData()), n);
                    } else {
                        response_.truncated = true;
                    }
                    r = parser_.Resume();
                    break;
                }

                case HttpParser::Result::kDone:
                    Finish(true);
                    return;

                case HttpParser::Result::kError:
                    ESP_LOGW(TAG, "响应解析失败 err=%d", static_cast<int>(parser_.Error()));
                    Finish(false);
                    return;
            }
        }
    }

    // ============================================================
    // 收尾
    // ============================================================

    /// @brief 收尾：释放 busy、摘回调、判连接复用，然后交付结果
    /// @param ok 响应是否完整收到并解析成功
    void HttpClient::Finish(bool ok) {
        // 只有抢到 busy 的那一方负责收尾：kDone / kError / ClosedCallback 可能
        // 在同一帧里连着到，后到的必须原地返回。
        if (!busy_.exchange(false, std::memory_order_acq_rel)) return;

        // 先摘回调再交付结果：回调里可能立刻发下一条，不能让它带着本次的槽
        CleanupCallbacks();

        if (ok) {
            if (!response_.keep_alive) {
                // 对端说要关：就地半关闭。否则下一条请求会撞上"Append 必失败"
                reusable_.store(false, std::memory_order_release);
                CloseTransport();
            }
        } else {
            reusable_.store(false, std::memory_order_release);
            CloseTransport();
        }

        // 响应移出成员再交付：回调里若直接发下一条，Send() 会 ResetResponse()，
        // 引用就指向被清空的对象了（旧实现传的正是成员引用）。
        Response out = std::move(response_);
        auto cb = std::move(callback_);
        callback_ = nullptr;
        if (cb) cb(ok, out);
    }

    // ============================================================
    // 中止
    // ============================================================

    /// @brief 强行中断连接
    void HttpClient::Abort() 
    {
        busy_.store(false, std::memory_order_release);
        CleanupCallbacks();
        reusable_.store(false, std::memory_order_release);
        CloseTransport();
    }

    // ============================================================
    // 回调桥
    // ============================================================

    /// @brief 数据接收回调桥接
    void HttpClient::DataThunk(void* ctx, const uint8_t* data, size_t len) 
    {
        static_cast<HttpClient*>(ctx)->OnData(data, len);
    }

    /// @brief 连接关闭回调桥接
    void HttpClient::ClosedThunk(void* ctx) 
    {
        auto* self = static_cast<HttpClient*>(ctx);
        // 先置死：此后再碰 transport_ 就是碰一块底层已经被回收的壳
        self->transport_dead_.store(true, std::memory_order_release);
        self->Finish(false);
    }

}  // namespace aw
