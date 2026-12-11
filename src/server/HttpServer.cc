#include "aw/HttpServer.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <new>
#include <sys/stat.h>

#include "HttpSession.h"
#include "aw/HttpResponse.h"
#include "aw/WebSocket.h"
#include "esp_log.h"
#include "my_background.h"
#include "my_tls.h"

#define TAG "AW"

// 404 兜底页：CMake 用 gzip -9 -n 生成 assets/aw_404.html.gz 并 EMBED_TXTFILES 嵌入
// （名字带 aw_ 前缀：EMBED_TXTFILES 只用 basename 生成符号，
//   叫 404.html.gz 会和其它组件里的同名文件撞符号；末字节是 NUL）
extern const char page404_start[] asm("_binary_aw_404_html_gz_start");
extern const char page404_end[]   asm("_binary_aw_404_html_gz_end");

namespace aw {

    using net::kWriteCopy;

    namespace {

        constexpr uint16_t kIdleRxTimeout = 5;
        constexpr size_t   kMaxFieldValue = 8 * 1024;

        bool StartsWithI(const std::string& s, const char* prefix) {
            size_t n = std::strlen(prefix);
            if (s.size() < n) return false;
            for (size_t i = 0; i < n; ++i) {
                if (std::tolower(static_cast<unsigned char>(s[i])) !=
                    std::tolower(static_cast<unsigned char>(prefix[i]))) {
                    return false;
                }
            }
            return true;
        }

        /// @brief 大小写不敏感地判断 s 里是否含 token（用于 Accept-Encoding: gzip）
        bool ContainsI(const std::string& s, const char* token) {
            const size_t n = std::strlen(token);
            if (n == 0 || s.size() < n) return false;
            for (size_t i = 0; i + n <= s.size(); ++i) {
                size_t j = 0;
                while (j < n && std::tolower(static_cast<unsigned char>(s[i + j])) ==
                                std::tolower(static_cast<unsigned char>(token[j]))) {
                    ++j;
                }
                if (j == n) return true;
            }
            return false;
        }

        /// @brief EMBED_TXTFILES 会在末尾补一个 NUL，长度要减掉
        inline size_t EmbeddedBinSize(const char* start, const char* end) {
            return static_cast<size_t>(end - start) - 1;
        }

        /// @brief 发送 404 兜底页（内嵌 gz）；客户端不接受 gzip 时退回纯文本
        /// @param close true 表示回完就关连接
        void Send404Page(HttpRequest& req, bool close) {
            const bool gzip = ContainsI(req.header("Accept-Encoding"), "gzip");

            if (gzip) {
                auto* r = new StaticResponse(404, page404_start,
                                             EmbeddedBinSize(page404_start, page404_end));
                r->SetContentType("text/html; charset=utf-8");
                r->AddHeader("Content-Encoding", "gzip");
                r->AddHeader("Vary", "Accept-Encoding");
                if (close) r->SetKeepAlive(false);
                req.Send(r);
                return;
            }

            auto* r = new BasicResponse(404, "text/plain", "Not Found");
            if (close) r->SetKeepAlive(false);
            req.Send(r);
        }

    }  // namespace

    // ============================================================
    // SessionPool
    // ============================================================

    SessionPool& SessionPool::Instance() 
    {
        static SessionPool pool;
        return pool;
    }

    SessionPool::SessionPool()
    {
        idle_timer_ = xTimerCreate(
            "SessIdle",
            pdMS_TO_TICKS(kIdleShrinkSec * 1000),
            pdFALSE,                       // 一次性：每次 Acquire/Release 重新 Arm
            this,
            &SessionPool::OnIdleTimer);
        if (!idle_timer_) {
            ESP_LOGE(TAG, "会话空闲定时器创建失败：会话池将不按时收缩");
        }
    }

    SessionPool::~SessionPool()
    {
        if (idle_timer_) {
            xTimerDelete(idle_timer_, portMAX_DELAY);
            idle_timer_ = nullptr;
        }
    }

    /// @brief 有会话活动就重置空闲计时（MyBackground 线程调用）
    void SessionPool::ArmTimer()
    {
        if (idle_timer_) xTimerReset(idle_timer_, 0);
    }

    /// @brief 申请一个会话
    /// @note 先用空闲槽；没有空闲槽但已创建数未达上限时 nothrow 新建一个；
    ///       分配失败与触顶都返回 nullptr，由 OnAccept 关连接（绝不 abort）。
    HttpSession* SessionPool::Acquire() 
    {
        ArmTimer();   // 整池静默计时从"最后一次申请或释放"算起

        // 1. 空闲槽优先：复用已撑大内部缓冲的对象，避免重新 malloc
        for (size_t i = 0; i < kCapacity; ++i) {
            if (slots_[i] && !used_[i]) {
                used_[i]  = true;
                tick_[i]  = ++tick_seq_;
                return slots_[i];
            }
        }

        // 2. 未达上限：按需创建
        if (created_ < kCapacity) {
            HttpSession* s = new (std::nothrow) HttpSession();
            if (!s) {
                ESP_LOGW("AW", "会话创建失败：new HttpSession 返回 null（已建 %u）",
                         (unsigned)created_);
                return nullptr;
            }
            for (size_t i = 0; i < kCapacity; ++i) {
                if (!slots_[i]) {
                    slots_[i] = s;
                    used_[i]  = true;
                    tick_[i]  = ++tick_seq_;
                    ++created_;
                    return s;
                }
            }
            // 理论上到不了（created_ < kCapacity 时必有空位），防御性释放
            delete s;
        }

        // 3. 池满（全部已创建且都在用）
        #if CONFIG_DEBUG_ASYNC_WEBSERVER
            ESP_LOGW("AW", "会话池满（上限 %u，已建 %u），各槽状态：",
                    (unsigned)kCapacity, (unsigned)created_);
            for (size_t i = 0; i < kCapacity; ++i) {
                ESP_LOGW("AW", "  [%u] created=%d in_use=%d",
                        (unsigned)i, (int)(slots_[i] != nullptr), (int)used_[i]);
            }
        #endif

        return nullptr;
    }

    /// @brief 归还一个会话
    /// @note 只标记空闲 + 重置空闲计时；实际回收交给 30 秒定时器投递的后台任务，
    ///       session 此刻已 DetachTransport、摘掉全部异步回调，到时 delete 安全。
    void SessionPool::Release(HttpSession* session) {
        ArmTimer();   // 与 Acquire 对称：归还也算"有活动"

        for (size_t i = 0; i < kCapacity; ++i) {
            if (slots_[i] != session) continue;
            used_[i] = false;
            tick_[i] = ++tick_seq_;   // 刚归还的标成最热，收缩时优先保留
            return;
        }
    }

    /// @brief 空闲定时器到期（Timer 守护任务上下文）
    /// @note 绝不在这里碰池数据（它只属于 MyBackground 线程），只投递收缩任务。
    void SessionPool::OnIdleTimer(TimerHandle_t t)
    {
        auto* pool = static_cast<SessionPool*>(pvTimerGetTimerID(t));
        if (!pool) return;

        // 已有收缩任务在队列/在跑就不重复投递
        bool expected = false;
        if (!pool->shrink_scheduled_.compare_exchange_strong(expected, true)) return;

        if (!MyBackground::GetInstance().Schedule(
                "SessShrink", &SessionPool::ShrinkTask,
                &SessionPool::ShrinkFreed, pool)) {
            pool->shrink_scheduled_.store(false);
            ESP_LOGW(TAG, "会话收缩任务调度失败，空闲会话暂留");
        }
    }

    /// @brief 后台线程执行的收缩：回收多余空闲槽，保留最热 kMinIdle 个
    /// @note 一次性定时器到期后不再自动重跑；若期间有会话活动，ArmTimer 会重新计时。
    void SessionPool::ShrinkIdle()
    {
        size_t idle = 0;
        for (size_t i = 0; i < kCapacity; ++i) {
            if (slots_[i] && !used_[i]) ++idle;
        }
        if (idle <= kMinIdle) return;

        const size_t before = created_;
        while (idle > kMinIdle) {
            size_t cold = kCapacity;
            for (size_t j = 0; j < kCapacity; ++j) {
                if (!slots_[j] || used_[j]) continue;
                if (cold == kCapacity || tick_[j] < tick_[cold]) cold = j;
            }
            if (cold == kCapacity) break;   // 没有可回收的，防御
            delete slots_[cold];
            slots_[cold] = nullptr;
            tick_[cold]  = 0;
            --created_;
            --idle;
        }
        #ifdef CONFIG_DEBUG_ASYNC_WEBSERVER
            ESP_LOGI(TAG, "会话池空闲收缩：%u → %u 个对象（保留 %u 个空闲）", (unsigned)before, (unsigned)created_, (unsigned)kMinIdle);
        #endif
    }

    bool SessionPool::ShrinkTask(void* arg)
    {
        static_cast<SessionPool*>(arg)->ShrinkIdle();
        return false;   // 一次性任务
    }

    void SessionPool::ShrinkFreed(void* arg)
    {
        static_cast<SessionPool*>(arg)->shrink_scheduled_.store(false);
    }

// ============================================================
// HttpSession
// ============================================================

    HttpSession::~HttpSession() = default;

    /// @brief 绑定server和transport
    void HttpSession::Attach(HttpServer* server, ITransport* transport) {
        server_    = server;
        transport_ = transport;
        in_use_    = true;

        early_response_  = false;
        upgraded_        = false;
        upgrade_target_  = nullptr;
        handler_         = nullptr;
        multipart_active_ = false;
        message_done_    = false;   
        part_value_.clear();

        parser_.Init(Direction::kRequest, server->Limits());
        req_.Reset();

        transport_->DataCallback(&HttpSession::DataThunk, this);
        transport_->ClosedCallback(&HttpSession::ClosedThunk, this);
        transport_->DrainCallback(nullptr, nullptr);
        transport_->SetRxTimeout(kIdleRxTimeout);
    }

    /// @brief 数据接收回调桥接
    void HttpSession::DataThunk(void* ctx, const uint8_t* data, size_t len) 
    {
        static_cast<HttpSession*>(ctx)->HandleData(data, len);
    }

    /// @brief 数据接收回调
    void HttpSession::HandleData(const uint8_t* data, size_t len) 
    {
        if (!in_use_ || early_response_ || upgraded_) return;
        Drive(parser_.Feed(data, len));
        // 保存剩余数据，下次继续
        parser_.KeepLeftover();
    }

    /// @brief 连接关闭回调桥接
    void HttpSession::ClosedThunk(void* ctx) 
    {
        static_cast<HttpSession*>(ctx)->HandleClosed();
    }

    /// @brief 连接关闭回调
    void HttpSession::HandleClosed() 
    {
        if (!in_use_) return;
        // 底层连接已被回收：删掉适配器，把会话还回池子
        ITransport* t = transport_;
        DetachTransport();
        delete t;
        // 连接断在半路时响应对象再没人推进，必须在这里收掉（否则每次 RST 漏一份）
        req_.AbortPending();
        ReleaseSelf();
    }

    /// @brief 关闭会话
    void HttpSession::Close() 
    {
        if (!in_use_) return;
        ITransport* t = transport_;
        DetachTransport();
        if (t) {
            t->Close();
            delete t;
        }
        ReleaseSelf();
    }

    /// @brief 将数据刷入底层
    void HttpSession::Flush() 
    {
        if (transport_) transport_->Flush();
    }

    /// @brief 断开传递接口，释放连接资源
    void HttpSession::DetachTransport() {
        if (!transport_) return;
        // 会话不再写这条连接了：放开 TxActive，让底层可以完成关闭（否则对端 FIN
        // 之后连接会一直等业务收尾，槽位跟着泄漏）
        transport_->SetTxActive(false);
        transport_->DataCallback(nullptr, nullptr);
        transport_->DrainCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
        transport_ = nullptr;
    }

    /// @brief 释放会话资源
    void HttpSession::ReleaseSelf() 
    {
        in_use_   = false;
        server_   = nullptr;
        handler_  = nullptr;
        upgraded_ = false;
        upgrade_target_ = nullptr;
        req_.Reset();
        SessionPool::Instance().Release(this);
    }

    /// @brief 将解析情况分发处理
    void HttpSession::Drive(HttpParser::Result r) 
    {
        for (;;) {
            switch (r) 
            {
            case HttpParser::Result::kNeedMore:
                return; 

            case HttpParser::Result::kHeadDone:
                if (!OnHead()) return;
                r = parser_.Resume();
                break;

            case HttpParser::Result::kBodyChunk:
                OnBodyChunk(parser_.ChunkData(), parser_.ChunkLen());
                r = parser_.Resume();
                break;

            case HttpParser::Result::kDone:
                OnMessageDone();
                if (!in_use_) return;                   // 响应同步完成并关连接
                // 本报文只交付一次：响应还在飞时必须停下，等 ResponseDone
                // → ResetForNext() → Drive(parser_.Resume()) 再继续解析后续报文。
                // 不设这道闸，keep-alive 的第二个请求字节一进来，Step() 会因为它
                // 仍处于 finished_ 状态而**反复**返回 kDone，导致 OnMessageDone
                // 与 Send() 无限重入（在飞的响应被 delete、drain 回调悬垂 → 堆损坏）。
                if (req_.ResponseStarted()) return;
                if (!parser_.HasBufferedData()) return; // 等下一个报文
                r = parser_.Resume();                   // keep-alive 粘包
                break;

            case HttpParser::Result::kError:
                OnParseError();
                return;
            }
        }
    }

    /// @brief 根据头部处理数据（路由、body上限、100-continue、multipart初始化）
    /// @return 返回 false 表示不要再继续解析这个连接的后续字节
    bool HttpSession::OnHead() {
        HttpMessage& msg = parser_.Message();
        body_delivered_ = 0;
        part_size_      = 0;
        part_value_.clear();
        req_.Init(server_, this, &msg);

        // 先定路由：收不收、收多大是路由说了算，不是解析器说了算
        handler_ = server_->MatchHandler(req_);
        if (!handler_) {
            SendError(404, "Not Found", true);
            return false;
        }
        if (!handler_->CheckAuth(req_)) {
            req_.RequestAuthentication();
            early_response_ = true;
            return false;
        }

        const uint64_t global_limit = server_->Limits().max_body;
        const uint64_t route_limit  = handler_->MaxBody() ? handler_->MaxBody() : global_limit;

        // 长度已知就直接判：超了**一个字节都不收**。
        // 位置很关键 —— 必须在回 100 Continue 之前，否则客户端会白灌一整份 body。
        if (msg.body_mode == BodyMode::kLength && msg.content_length > route_limit) {
            SendError(413, "Payload Too Large", true);
            return false;
        }

        // 没有 Content-Length 时总量只能边收边计。只有声明了流式消费的路由
        // 才让 SetMaxBody 生效，避免"没人消费的大 body"灌进普通端点。
        parser_.SetBodyLimit(handler_->AcceptsStream() ? route_limit : global_limit);

        // 100-continue：确定要收 body 之后才回执，客户端才会继续发
        if (msg.expect_continue && msg.body_mode != BodyMode::kNone) {
            static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
            transport_->Append(kContinue, sizeof(kContinue) - 1, kWriteCopy);
            transport_->Flush();
        }

        // 大 body / multipart 一律不聚合，避免整块进堆
        if (msg.is_multipart) {
            parser_.SetAggregate(false);
            multipart_.Init(msg.boundary, this);
            multipart_active_ = true;
        }

        return true;
    }

    void HttpSession::OnBodyChunk(const uint8_t* data, size_t len) 
    {
        if (early_response_) return;

        if (multipart_active_) {
            if (!multipart_.Feed(data, len)) {
                SendError(400, "Bad multipart body", true);
            }
            return;
        }
        if (handler_ && handler_->WantsBody()) {
            // chunked 时 content_length 为 0，表示总量未知（只能边收边报 index）
            const uint64_t total = parser_.Message().content_length;
            handler_->HandleBody(req_, data, len, body_delivered_, total);
        }
        body_delivered_ += len;
    }

    /// @brief 报文处理完成
    void HttpSession::OnMessageDone() 
    {
        if (message_done_) return;     // 幂等：kDone 可能被重复抛出，不能重复交付
        message_done_ = true;
        HttpMessage& msg = parser_.Message();

        if (multipart_active_) {
            if (!multipart_.Finish()) {
                SendError(400, "Bad multipart body", true);
                return;
            }
            multipart_active_ = false;
        } else if (!msg.is_multipart && msg.aggregated &&
                StartsWithI(msg.HeaderValue("Content-Type"),
                            "application/x-www-form-urlencoded")) {
            msg.AddQueryParams(msg.body, true);
        }

        if (early_response_) return;

        if (handler_) handler_->HandleRequest(req_);
        if (in_use_ && handler_ && !req_.ResponseStarted()) {
            Send404Page(req_, false);
        }
    }

    void HttpSession::OnParseError() 
    {
        int16_t code = 400;
        switch (parser_.Error()) {
        case HttpError::kHeaderTooLarge:
        case HttpError::kTooManyHeaders:
                code = 431;
                break;
        case HttpError::kBodyTooLarge:
                code = 413;
                break;
        case HttpError::kUnsupportedVersion:
                code = 505;
                break;
            default:
                break;
        }
        ESP_LOGW(TAG, "解析失败: err=%d → %d", static_cast<int>(parser_.Error()), code);
        SendError(code, "Bad Request", true);
    }

    void HttpSession::SendError(int16_t code, const char* text, bool close) 
    {
        if (early_response_) return;
        early_response_ = true;
        req_.Init(server_, this, &parser_.Message());
        if (code == 404) {                 // 404 统一发内嵌兜底页
            Send404Page(req_, close);
            return;
        }
        auto* response = new BasicResponse(code, "text/plain", text);
        if (close) response->SetKeepAlive(false);
        req_.Send(response);
    }

    /// @brief 会话重用
    void HttpSession::ResetForNext() 
    {
        parser_.Reset();
        parser_.SetAggregate(true);
        req_.Reset();
        handler_        = nullptr;
        message_done_   = false;
        part_size_      = 0;
        body_delivered_ = 0;
        part_value_.clear();
    }

    /// @brief 结束响应
    void HttpSession::ResponseDone(HttpResponse* resp) 
    {
        const bool keep = resp->KeepAlive() && parser_.Message().keep_alive && !early_response_;
        const bool self_delimited = resp->SelfDelimited();
        const bool http10 = parser_.Message().version == Version::kHttp10;
        delete resp;
        // 响应发完了：取消"我还在写"，底层才能回收连接（对端已 FIN 时立即关）
        if (transport_) transport_->SetTxActive(false);

        if (keep && in_use_) {
            ResetForNext();
            if (parser_.HasBufferedData()) Drive(parser_.Resume());
        } else if (http10 && !self_delimited) {
            // HTTP/1.0 且没有长度/chunked：结束只能靠 FIN 告诉对端，必须主动关
            Close();
        } else {
            FinishSession();
        }
    }

    /// @brief 非 keep-alive 响应的收尾：还槽，但不主动 tcp_close
    /// @note "响应发完就撒手"，由客户端 先 FIN（wget/curl/浏览器拿到
    ///       Content-Length 或 chunked 终止块后都会关），
    ///      本端走被动关闭，不进 TIME_WAIT。
    /// @note 撒手后这条连接不再有 on_data/on_drain 回调，剩下的字节没人处理；
    ///       它由 kIdleRxTimeout(5s) 兜底回收，期间**不占会话槽**。
    void HttpSession::FinishSession() 
    {
        if (!in_use_) return;
        ITransport* t = transport_;
        DetachTransport();   // 摘回调、SetTxActive(false)
        delete t;            // 只删包装对象，连接本体归 ConnPool
        req_.AbortPending();
        ReleaseSelf();
    }

    /// @brief 完成 websocket 升级
    void HttpSession::UpgradeDone(HttpResponse* resp) 
    {
        WebSocketServer* ws = upgrade_target_;
        ITransport* t       = transport_;
        std::string leftover = parser_.TakeRemaining();

        DetachTransport();
        upgraded_ = true;
        delete resp;

        if (ws && t) {
            ws->Attach(t, std::move(leftover));
        } else if (t) {
            t->Close();
            delete t;
        }
        ReleaseSelf();
    }

    /// @brief 获取远端 IP 地址（网络字节序）
    uint32_t HttpSession::PeerIp() const { return transport_ ? transport_->PeerIp() : 0; }
    
    /// @brief 获取远端端口
    uint16_t HttpSession::PeerPort() const { return transport_ ? transport_->PeerPort() : 0; }

    // ---------- IMultipartSink ----------

    /// @brief 开始接收一个 part（记录 multipart 参数）
    void HttpSession::OnPartBegin(const std::string& name, const std::string& filename, const std::string& /*content_type*/, bool is_file) 
    {
        part_name_     = name;
        part_filename_ = filename;
        part_value_.clear();
        part_size_     = 0;
        part_is_file_  = is_file;
    }

    /// @brief 接收 part 数据
    bool HttpSession::OnPartData(const uint8_t* data, size_t len) 
    {
        if (part_is_file_) {
            if (handler_ && handler_->WantsUpload()) {
                handler_->HandleUpload(req_, part_filename_, part_size_, data, len, false);
            }
            part_size_ += len;
            return true;
        }
        if (part_value_.size() < kMaxFieldValue) {
            size_t n = std::min(len, kMaxFieldValue - part_value_.size());
            part_value_.append(reinterpret_cast<const char*>(data), n);
        }
        return true;
    }

    /// @brief 接收一个 part 结束
    void HttpSession::OnPartEnd() 
    {
        if (part_is_file_) {
            if (handler_ && handler_->WantsUpload()) {
                handler_->HandleUpload(req_, part_filename_, part_size_, nullptr, 0, true);
            }
            return;
        }
        if (!part_name_.empty()) {
            Param p;
            p.name      = part_name_;
            p.value     = part_value_;
            p.from_form = true;
            parser_.Message().params.push_back(std::move(p));
        }
        part_value_.clear();
    }

    // ============================================================
    // CallbackHandler
    // ============================================================

    CallbackHandler::CallbackHandler(std::string uri, uint8_t method_mask)
        : uri_(std::move(uri))
        , method_mask_(method_mask) 
    {
        if (uri_.size() > 2 && uri_.compare(0, 2, "/*") == 0) {
            match_kind_ = kSuffix;
            match_arg_  = uri_.substr(1);            // "/*.css" → "*.css"
        } else if (!uri_.empty() && uri_.back() == '*') {
            match_kind_ = kPrefix;
            match_arg_  = uri_.substr(0, uri_.size() - 1);   // "/api/*" → "/api/"
        }
    }

    CallbackHandler::~CallbackHandler() = default;

    /// @brief 检查处理器能否处理该请求
    bool CallbackHandler::CanHandle(HttpRequest& req) {
        if (!on_request_ || uri_.empty()) return false;
        if ((method_mask_ & MethodBit(req.method())) == 0) return false;

        const std::string& path = req.path();
        // @perf 【#6】旧版在这里 substr 出 suffix/prefix 临时串，现在直接比
        switch (match_kind_) 
        {
          case kSuffix: return path.size() >= match_arg_.size() &&
                    path.compare(path.size() - match_arg_.size(), match_arg_.size(), match_arg_) == 0;
          case kPrefix: return path.compare(0, match_arg_.size(), match_arg_) == 0;
          default: break;
        }

        if (path == uri_) return true;
        // 目录式前缀：uri + "/"
        if (path.size() > uri_.size() && path.compare(0, uri_.size(), uri_) == 0 && path[uri_.size()] == '/') 
        {
            return true;
        }
        return false;
    }

    /// @brief 处理请求
    void CallbackHandler::HandleRequest(HttpRequest& req) 
    {
        if (on_request_) {
            on_request_(req);
        } else {
            req.Send(500, "text/plain", "No handler");
        }
    }

    /// @brief 处理上传
    void CallbackHandler::HandleUpload(HttpRequest& req, const std::string& filename, uint64_t index, const uint8_t* data, size_t len, bool final) 
    {
        if (on_upload_) on_upload_(req, filename, index, data, len, final);
    }

    /// @brief 处理 body
    void CallbackHandler::HandleBody(HttpRequest& req, const uint8_t* data, size_t len, uint64_t index, uint64_t total) 
    {
        if (on_body_) on_body_(req, data, len, index, total);
    }

    // ============================================================
    // StaticHandler
    // ============================================================

    StaticHandler::StaticHandler(std::string uri, std::string root, std::string cache_control)
        : cache_control_(std::move(cache_control)) 
    {
        uri_ = uri;
        if (uri_.empty()) uri_ = "/";
        if (uri_.size() > 1 && uri_.back() == '/') uri_.pop_back();

        root_ = root.empty() ? "/" : root;
        if (root_.back() == '/') root_.pop_back();
    }

    bool StaticHandler::CanHandle(HttpRequest& req) 
    {
        if (req.method() != Method::kGet) return false;
        if (req.path().compare(0, uri_.size(), uri_) != 0) return false;
        std::string path;
        bool gzip = false;
        return Resolve(req, &path, &gzip);
    }

    void StaticHandler::HandleRequest(HttpRequest& req) {
        std::string path;
        bool gzip = false;
        if (!Resolve(req, &path, &gzip)) {
            Send404Page(req, false);
            return;
        }

        struct stat st{};
        if (::stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
            Send404Page(req, false);
            return;
        }

        const std::string etag = std::to_string(static_cast<long long>(st.st_size));
        if (!last_modified_.empty() && last_modified_ == req.header("If-Modified-Since")) {
            req.Send(304);
            return;
        }
        if (!cache_control_.empty() && req.hasHeader("If-None-Match") &&
            req.header("If-None-Match") == etag) {
            auto* r = new BasicResponse(304, "", "");
            r->AddHeader("Cache-Control", cache_control_);
            r->AddHeader("ETag", etag);
            req.Send(r);
            return;
        }

        auto* response = new FileResponse(path, "", false);
        if (!response->Valid()) {
            delete response;
            Send404Page(req, false);
            return;
        }
        if (gzip) response->AddHeader("Vary", "Accept-Encoding");
        if (!last_modified_.empty()) response->AddHeader("Last-Modified", last_modified_);
        if (!cache_control_.empty()) {
            response->AddHeader("Cache-Control", cache_control_);
            response->AddHeader("ETag", etag);
        }
        req.Send(response);
    }

    /// @brief 解析请求的真实文件
    /// @note 真实文件不存在时，尝试.gz文件
    bool StaticHandler::Resolve(HttpRequest& req, std::string* out_path, bool* out_gzip) 
    {
        std::string rel = req.path().substr(uri_.size());
        // ".." 目录穿越防护
        if (rel.find("..") != std::string::npos) return false;
        // 默认文件
        if (rel.empty() || rel.back() == '/') rel += default_file_;
        std::string full = root_ + rel;

        struct stat st{};
        if (::stat(full.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            *out_path = full;
            *out_gzip = false;
            return true;
        }
        std::string gz = full + ".gz";
        if (::stat(gz.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            *out_path = gz;
            *out_gzip = true;
            return true;
        }
        return false;
    }

    // ============================================================
    // HttpServer
    // ============================================================

    struct HttpServer::Impl {
        std::vector<HttpHandler*> handlers;
        std::vector<RewriteRule>  rewrites;
        CallbackHandler           default_handler{"/", kMaskAny};

        ~Impl() {
            for (auto* h : handlers) delete h;
        }
    };

    HttpServer::HttpServer(uint16_t port)
        : impl_(new Impl())
        , server_(IPADDR4_INIT(0), port) 
    {
        server_.OnAccept(
            [](void* arg, AsyncConnection* conn) {
                static_cast<HttpServer*>(arg)->OnAccept(conn);
            }, 
            this);
    }

    HttpServer::~HttpServer() 
    {
        End();
    }

    /// @brief 启动TLS
    /// @param tx_capacity 发送缓冲区容量，单位字节
    /// @param cert_pem cert
    /// @param key_pem key
    bool HttpServer::EnableTls(size_t tx_capacity, const char* cert_pem, const char* key_pem) 
    {
        if (tls_enabled_) return true;

        TlsServerConfig cfg{};
        cfg.cert_pem    = (cert_pem && key_pem) ? cert_pem : default_cert_pem;
        cfg.key_pem     = (cert_pem && key_pem) ? key_pem : default_key_pem;
        cfg.tx_capacity = tx_capacity;

        auto& tls = TlsServer::GetInstance();
        if (!tls.Begin(cfg)) {
            ESP_LOGE(TAG, "TLS 初始化失败: %s", tls.LastError());
            return false;
        }
        tls_enabled_ = true;
        ESP_LOGI(TAG, "HTTPS 已启用");
        return true;
    }

    /// @brief 启动服务器
    void HttpServer::Begin() 
    {
        if (begun_) return;
        begun_ = true;
        server_.SetNoDelay(true);
        server_.Begin();
        ESP_LOGI(TAG, "HTTP%s 服务已启动", tls_enabled_ ? "S" : "");
    }

    void HttpServer::End() 
    {
        if (!begun_) return;
        begun_ = false;
        server_.End();
    }

    /// @brief 接收回调函数
    void HttpServer::OnAccept(AsyncConnection* conn) 
    {
        if (!conn) return;

        HttpSession* session = SessionPool::Instance().Acquire();
        if (!session) {
            ESP_LOGW(TAG, "会话池满，拒绝连接");
            conn->Close();
            return;
        }

        if (!tls_enabled_) {
            conn->SetRxTimeout(kIdleRxTimeout);
            session->Attach(this, net::WrapConnection(conn));
            return;
        }

        auto& tls = TlsServer::GetInstance();
        TlsConnection* tls_conn = tls.Accept(conn, false);
        if (!tls_conn) {
            ESP_LOGE(TAG, "TLS 升级失败: %s", tls.LastError());
            SessionPool::Instance().Release(session);
            conn->Close();
            return;
        }
        conn->SetRxTimeout(3);
        session->Attach(this, net::WrapTls(tls_conn, conn));
    }

    /// @brief 添加一个 HTTP 处理器
    HttpHandler& HttpServer::AddHandler(HttpHandler* handler) 
    {
        impl_->handlers.push_back(handler);
        return *handler;
    }

    /// @brief 移除一个 HTTP 处理器
    bool HttpServer::RemoveHandler(HttpHandler* handler) 
    {
        auto& v = impl_->handlers;
        auto it = std::find(v.begin(), v.end(), handler);
        if (it == v.end()) return false;
        v.erase(it);
        delete handler;
        return true;
    }

    /// @brief 添加一个路由
    CallbackHandler& HttpServer::On(const char* uri, RouterFn fn) 
    {
        return On(uri, kMaskAny, std::move(fn));
    }

    /// @brief 添加一个路由
    CallbackHandler& HttpServer::On(const char* uri, uint8_t method_mask, RouterFn fn) 
    {
        auto* handler = new CallbackHandler(uri ? uri : "", method_mask);
        handler->OnRequest(std::move(fn));
        return static_cast<CallbackHandler&>(AddHandler(handler));
    }

    /// @brief 添加一个路由（带上传回调）
    CallbackHandler& HttpServer::On(const char* uri, uint8_t method_mask, RouterFn fn, UploadFn up) 
    {
        auto& handler = On(uri, method_mask, std::move(fn));
        handler.OnUpload(std::move(up));
        return handler;
    }

    /// @brief 添加一个路由（带上传和body回调）
    CallbackHandler& HttpServer::On(const char* uri, uint8_t method_mask, RouterFn fn, UploadFn up, BodyFn body) {
        auto& handler = On(uri, method_mask, std::move(fn));
        handler.OnUpload(std::move(up));
        handler.OnBody(std::move(body));
        return handler;
    }

    StaticHandler& HttpServer::ServeStatic(const char* uri, const char* root, const char* cache_control) 
    {
        auto* handler = new StaticHandler(uri ? uri : "/", root ? root : "/", cache_control ? cache_control : "");
        return static_cast<StaticHandler&>(AddHandler(handler));
    }

    void HttpServer::OnNotFound(RouterFn fn) { impl_->default_handler.OnRequest(std::move(fn)); }
    void HttpServer::OnFileUpload(UploadFn fn) { impl_->default_handler.OnUpload(std::move(fn)); }
    void HttpServer::OnRequestBody(BodyFn fn) { impl_->default_handler.OnBody(std::move(fn)); }

    /// @brief 添加 1 条重写规则
    void HttpServer::Rewrite(const char* from, const char* to) {
        RewriteRule rule;
        rule.from = from ? from : "";
        std::string target = to ? to : "";
        size_t q = target.find('?');
        if (q == std::string::npos) {
            rule.to = target;
        } else {
            rule.to     = target.substr(0, q);
            rule.params = target.substr(q + 1);
        }
        impl_->rewrites.push_back(std::move(rule));
    }

    /// @brief 根据规则重写请求路径
    void HttpServer::ApplyRewrites(HttpRequest& req) 
    {
        if (impl_->rewrites.empty()) return;
        for (const auto& rule : impl_->rewrites) {
            if (rule.match(req.path())) {
                req.MutableMessage().path = rule.to;
                if (!rule.params.empty()) {
                    req.MutableMessage().AddQueryParams(rule.params, false);
                }
            }
        }
    }

HttpHandler* HttpServer::MatchHandler(HttpRequest& req) {
    ApplyRewrites(req);
    for (auto* h : impl_->handlers) {
        if (h->Filter(req) && h->CanHandle(req)) return h;
    }
    // 默认处理器（onNotFound/onFileUpload/onRequestBody）匹配所有未被路由的请求
    auto& fallback = impl_->default_handler;
    if (fallback.HasAnyCallback() && fallback.Filter(req)) return &fallback;
    return nullptr;
}

}  // namespace aw
