#include "aw/HttpProtocol.h"

#include <cstdio>
#include <utility>

#include "aw/HttpSerializer.h"
#include "esp_log.h"

#define TAG "AW-HTTPC"

namespace aw {

    // ============================================================
    // Head
    // ============================================================

    /// @brief 在响应中查询某个头
    const std::string* HttpProtocol::Head::FindHeader(const char* name) const 
    {
        for (const auto& h : headers) {
            if (IEquals(h.name, name)) return &h.value;
        }
        return nullptr;
    }

    /// @brief 在响应中查询某个头的值
    const std::string& HttpProtocol::Head::HeaderValue(const char* name) const {
        static const std::string kEmpty;
        const std::string* v = FindHeader(name);
        return v ? *v : kEmpty;
    }

    // ============================================================
    // 构造 / 析构
    // ============================================================

    HttpProtocol::HttpProtocol(ITransport* transport, bool owns_transport)
        : transport_(transport)
        , owns_(owns_transport)
    {
        parser_.Init(Direction::kResponse, limits_);
        if (transport_) transport_->SetRxTimeout(rx_timeout_s_);
    }

    HttpProtocol::~HttpProtocol() 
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

    void HttpProtocol::SetLimits(const HttpLimits& limits) 
    {
        limits_ = limits;
        parser_.Init(Direction::kResponse, limits_);
    }

    void HttpProtocol::SetHeader(std::string name, std::string value) 
    {
        extra_headers_.push_back({std::move(name), std::move(value)});
    }

    // ============================================================
    // 内部：状态检查 / 清理
    // ============================================================

    /// @brief 获取发送资格
    bool HttpProtocol::Begin() 
    {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire) ||
            !reusable_.load(std::memory_order_acquire)) {
            return false;
        }
        // exchange 而不是 load+set：两个线程同时 Get 时只有一个能进来
        return !busy_.exchange(true, std::memory_order_acq_rel);
    }

    /// @brief 摘回调；底层已回收时**一个字段都不碰**
    void HttpProtocol::CleanupCallbacks() {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire)) return;
        transport_->DataCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
    }

    /// @brief 关闭底层传输
    void HttpProtocol::CloseTransport() 
    {
        if (!transport_ || transport_dead_.load(std::memory_order_acquire)) return;
        transport_->Close();
    }

    /// @brief 判断是否能够支持重用
    bool HttpProtocol::Reusable() const 
    {
        return reusable_.load(std::memory_order_acquire) &&
            !transport_dead_.load(std::memory_order_acquire) && transport_ != nullptr;
    }

    /// @brief 清空响应
    void HttpProtocol::ResetHead() 
    {
        response_head_.status     = 0;
        response_head_.reason.clear();
        response_head_.headers.clear();
        response_head_.content_length = 0;
        response_head_.keep_alive = true;
    }

    // ============================================================
    // 组请求
    // ============================================================

    /// @brief 填起始行（复用 request_ 的槽位容量）
    void HttpProtocol::PrepareRequest(Method m, const std::string& target) 
    {
        request_.Clear();
        request_.is_request = true;
        request_.method     = m;
        request_.target     = target.empty() ? "/" : target;

        // 刻意不调 ParseTarget()：BuildRequestHead 优先发 target 原文，path/query
        // 只在 target 为空时才被读到。
    }

    /// @brief 通过Get方法发送请求
    void HttpProtocol::Get(const std::string& host, const std::string& path, Callback cb) 
    {
        if (!Begin()) {
            if (cb) {
                Event ev;
                ev.type    = Event::Type::kError;
                ev.failure = Failure::kBusy;
                cb(ev);
            }
            return;
        }

        PrepareRequest(Method::kGet, path);
        // @perf 走零分配重载：槽位 capacity 够时连头名字都不拷贝
        request_.AddHeader("Host", 4, host.data(), host.size());
        Send(std::move(cb));
    }

    /// @brief 通过Post方法发送请求
    void HttpProtocol::Post(const std::string& host, const std::string& path,
                        const std::string& content_type, const std::string& body,
                        Callback cb) 
    {
        if (!Begin()) {
            if (cb) {
                Event ev;
                ev.type    = Event::Type::kError;
                ev.failure = Failure::kBusy;
                cb(ev);
            }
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


    void HttpProtocol::Request(const HttpMessage& req, Callback cb) {
        if (!Begin()) {
            if (cb) {
                Event ev;
                ev.type    = Event::Type::kError;
                ev.failure = Failure::kBusy;
                cb(ev);
            }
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
    bool HttpProtocol::AppendData(const void* data, size_t len) {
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

    /// @brief 初始化一次会话（调用前必须 Begin 成功）
    void HttpProtocol::StartSession(Callback cb) {
        ResetHead();
        callback_ = std::move(cb);

        // 响应体不在组件里聚合：解析出一块就通过 kBody 交出去。
        parser_.Init(Direction::kResponse, limits_);
        parser_.SetAggregate(false);

        transport_->DataCallback(&HttpProtocol::DataThunk, this);
        transport_->ClosedCallback(&HttpProtocol::ClosedThunk, this);
    }

    /// @brief 发送请求
    void HttpProtocol::Send(Callback cb) {
        StartSession(std::move(cb));

        // 头写进复用缓冲：keep-alive 稳态下这里零分配
        head_.clear();
        AppendRequestHead(head_, request_, /*keep_alive=*/true, extra_headers_);

        // 头与体分两次追加：大 body 不再整份拷进临时串。
        if (!AppendData(head_.data(), head_.size())) {
            Finish(false, Failure::kSendFailed);
            return;
        }
        if (!request_.body.empty() &&
            !AppendData(request_.body.data(), request_.body.size())) {
            Finish(false, Failure::kSendFailed);
            return;
        }
    }

    // ============================================================
    // chunked 上传
    // ============================================================

    void HttpProtocol::BeginUpload(const HttpMessage& req, Callback cb) {
        if (!Begin()) {
            if (cb) {
                Event ev;
                ev.type    = Event::Type::kError;
                ev.failure = Failure::kBusy;
                cb(ev);
            }
            return;
        }

        {
            std::lock_guard<std::mutex> lock(upload_mutex_);
            uploading_.store(true, std::memory_order_release);
        }

        request_.Clear();
        request_.is_request = true;
        request_.method     = req.method;
        request_.target     = req.target;
        if (req.target.empty()) {
            request_.path  = req.path;
            request_.query = req.query;
        }
        request_.body_mode      = BodyMode::kChunked;
        request_.content_length = 0;
        request_.body.clear();

        for (size_t i = 0; i < req.HeaderCount(); ++i) {
            const Header& h = req.HeaderAt(i);
            request_.AddHeader(h.name.data(), h.name.size(), h.value.data(), h.value.size());
        }

        StartSession(std::move(cb));

        head_.clear();
        AppendRequestHead(head_, request_, /*keep_alive=*/true, extra_headers_);
        if (!AppendData(head_.data(), head_.size())) {
            {
                std::lock_guard<std::mutex> lock(upload_mutex_);
                uploading_.store(false, std::memory_order_release);
            }
            Finish(false, Failure::kSendFailed);
        }
    }

    bool HttpProtocol::WriteBody(const void* data, size_t len) {
        if (len == 0) {
            return uploading_.load(std::memory_order_acquire) &&
                   busy_.load(std::memory_order_acquire);
        }
        if (data == nullptr) return false;

        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(upload_mutex_);
            if (!uploading_.load(std::memory_order_acquire) ||
                !busy_.load(std::memory_order_acquire) ||
                !transport_ || transport_dead_.load(std::memory_order_acquire)) {
                return false;
            }
            head_.clear();
            AppendChunk(head_, data, len);
            ok = AppendData(head_.data(), head_.size());
            if (!ok) uploading_.store(false, std::memory_order_release);
        }
        if (!ok) Finish(false, Failure::kSendFailed);
        return ok;
    }

    bool HttpProtocol::EndBody() {
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(upload_mutex_);
            if (!uploading_.load(std::memory_order_acquire) ||
                !busy_.load(std::memory_order_acquire) ||
                !transport_ || transport_dead_.load(std::memory_order_acquire)) {
                return false;
            }
            head_.clear();
            head_.append("0\r\n\r\n", 5);
            ok = AppendData(head_.data(), head_.size());
            uploading_.store(false, std::memory_order_release);
        }
        if (!ok) Finish(false, Failure::kSendFailed);
        return ok;
    }

    // ============================================================
    // 接收
    // ============================================================

    /// @brief 数据接收回调
    void HttpProtocol::OnData(const uint8_t* data, size_t len) 
    {
        if (!busy_.load(std::memory_order_acquire)) return;
        Drive(parser_.Feed(data, len));
        // 同 HttpSession：窗口指向传输层缓冲，回调返回前要把未解析字节转成自有。
        // 这里通常一个字节都没有（一条响应吃完才收尾），只是防御管线化的脏响应。
        parser_.KeepLeftover();
    }

    /// @brief 把事件交给回调（拷贝一份，kHead/kBody 之后还要继续用 callback_）
    void HttpProtocol::Emit(const Event& ev)
    {
        auto cb = callback_;
        if (cb) cb(ev);
    }

    /// @brief 分发解析结果：头先交付，body 逐块流出，组件内不做聚合
    void HttpProtocol::Drive(HttpParser::Result r) 
    {
        for (;;) {
            switch (r) {
                case HttpParser::Result::kNeedMore:
                    return;

                case HttpParser::Result::kHeadDone: {
                    HttpMessage& msg = parser_.Message();
                    response_head_.status  = msg.status;
                    response_head_.reason  = msg.reason;
                    response_head_.content_length = msg.content_length;
                    // 解析器的 PostProcessHead 已经从 Connection 头推出了这个
                    response_head_.keep_alive = msg.keep_alive;
                    response_head_.headers.assign(msg.headers.begin(),
                                            msg.headers.begin() +
                                                static_cast<std::ptrdiff_t>(msg.HeaderCount()));
                    Event ev;
                    ev.type = Event::Type::kHead;
                    ev.head = response_head_;   // 按值快照，回调里可以安全持有
                    Emit(ev);
                    r = parser_.Resume();
                    break;
                }

                case HttpParser::Result::kBodyChunk: {
                    Event ev;
                    ev.type = Event::Type::kBody;
                    ev.data = parser_.ChunkData();  // 仅在回调期间有效
                    ev.len  = parser_.ChunkLen();
                    Emit(ev);
                    r = parser_.Resume();
                    break;
                }

                case HttpParser::Result::kDone:
                    Finish(true, Failure::kNone);
                    return;

                case HttpParser::Result::kError:
                    ESP_LOGW(TAG, "响应解析失败 err=%d", static_cast<int>(parser_.Error()));
                    Finish(false, Failure::kParseError);
                    return;
            }
        }
    }

    // ============================================================
    // 收尾
    // ============================================================

    /// @brief 收尾：释放 busy、摘回调、判连接复用，然后交付结束事件
    /// @param ok 响应是否完整收到并解析成功
    /// @param failure 失败原因（ok=false 时有效）
    void HttpProtocol::Finish(bool ok, Failure failure) {
        // 上传侧可能还在 WriteBody/EndBody 里；先把上传关掉并等它退出临界区。
        {
            std::lock_guard<std::mutex> lock(upload_mutex_);
            uploading_.store(false, std::memory_order_release);
        }

        // 只有抢到 busy 的那一方负责收尾：kDone / kError / ClosedCallback 可能
        // 在同一帧里连着到，后到的必须原地返回。
        if (!busy_.exchange(false, std::memory_order_acq_rel)) return;

        // 先摘回调再交付结果：回调里可能立刻发下一条，不能让它带着本次的槽
        CleanupCallbacks();

        if (ok) {
            if (!response_head_.keep_alive) {
                // 对端说要关：就地半关闭。否则下一条请求会撞上"Append 必失败"
                reusable_.store(false, std::memory_order_release);
                CloseTransport();
            }
        } else {
            reusable_.store(false, std::memory_order_release);
            CloseTransport();
        }

        // head/body 已经在事件里交出去了；这里只发终态，不再搬运 response_head_。
        // 先 move callback_ 再调：回调里可立刻发下一条，不会复用本次的槽。
        Event ev;
        ev.type    = ok ? Event::Type::kDone : Event::Type::kError;
        ev.failure = ok ? Failure::kNone : failure;
        auto cb = std::move(callback_);
        callback_ = nullptr;
        if (cb) cb(ev);
    }

    // ============================================================
    // 中止
    // ============================================================

    /// @brief 强行中断连接
    void HttpProtocol::Abort() 
    {
        {
            std::lock_guard<std::mutex> lock(upload_mutex_);
            uploading_.store(false, std::memory_order_release);
        }
        busy_.store(false, std::memory_order_release);
        CleanupCallbacks();
        reusable_.store(false, std::memory_order_release);
        CloseTransport();
    }

    // ============================================================
    // 回调桥
    // ============================================================

    /// @brief 数据接收回调桥接
    void HttpProtocol::DataThunk(void* ctx, const uint8_t* data, size_t len) 
    {
        static_cast<HttpProtocol*>(ctx)->OnData(data, len);
    }

    /// @brief 连接关闭回调桥接
    void HttpProtocol::ClosedThunk(void* ctx) 
    {
        auto* self = static_cast<HttpProtocol*>(ctx);
        // 先置死：此后再碰 transport_ 就是碰一块底层已经被回收的壳
        self->transport_dead_.store(true, std::memory_order_release);
        self->Finish(false, Failure::kPeerClosed);
    }

}  // namespace aw
