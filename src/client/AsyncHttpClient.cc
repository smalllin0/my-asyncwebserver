#include "aw/AsyncHttpClient.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include <esp_log.h>
#include <lwip/err.h>
#include <lwip/ip_addr.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include "aw/HttpMessage.h"
#include "aw/HttpProtocol.h"
#include "aw/Url.h"
#include "my_background.h"
#include "my_tls.h"

#define TAG "AW-ASYNC-HTTP"

namespace aw {
namespace {

struct DeferredTask final : BgTask {
    explicit DeferredTask(std::function<void()> fn) {
        emplace<std::function<void()>>(std::move(fn));
    }

    bool Run() override {
        (*get<std::function<void()>>())();
        return false;
    }
};

bool PostToBackground(std::function<void()> fn) {
    return MyBackground::GetInstance().Schedule<DeferredTask>(
        "aw_async_http", std::move(fn));
}

std::string ToUpper(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

bool ResolveIPv4(const std::string& host, ip_addr_t& out) {
    if (host.empty()) return false;

    ip_addr_t literal{};
    if (ipaddr_aton(host.c_str(), &literal) != 0) {
        out = literal;
        out.type = IPADDR_TYPE_V4;
        return true;
    }

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* result = nullptr;
    const int rc = lwip_getaddrinfo(host.c_str(), nullptr, &hints, &result);
    if (rc != 0 || result == nullptr) {
        ESP_LOGW(TAG, "DNS failed for %s (rc=%d)", host.c_str(), rc);
        return false;
    }

    bool ok = false;
    for (auto* item = result; item != nullptr; item = item->ai_next) {
        if (item->ai_family != AF_INET || item->ai_addr == nullptr) continue;
        const auto* addr = reinterpret_cast<const struct sockaddr_in*>(item->ai_addr);
        out.type = IPADDR_TYPE_V4;
        out.u_addr.ip4.addr = addr->sin_addr.s_addr;
        ok = true;
        break;
    }
    lwip_freeaddrinfo(result);
    return ok;
}

bool EnsureTlsClient() {
    static std::atomic<bool> ready{false};
    if (ready.load(std::memory_order_acquire)) return true;

    TlsClientConfig config;
    config.use_crt_bundle = true;
    config.verify = true;
    config.require_hostname = true;
    config.hostname = nullptr;  // 每条连接自己带 hostname，支持多域名

    if (!TlsClient::GetInstance().Begin(config)) {
        ESP_LOGE(TAG, "TLS init failed: %s", TlsClient::GetInstance().LastError());
        return false;
    }
    ready.store(true, std::memory_order_release);
    return true;
}

HttpClientError MapFailure(Failure failure) {
    using F = Failure;
    switch (failure) {
        case F::kSendFailed: return HttpClientError::kSendFailed;
        case F::kParseError: return HttpClientError::kParseError;
        case F::kPeerClosed: return HttpClientError::kPeerClosed;
        case F::kAborted:    return HttpClientError::kAborted;
        case F::kBusy:       return HttpClientError::kBadRequest;
        case F::kNone:
        default:             return HttpClientError::kUnknown;
    }
}

}  // namespace

const std::string* HttpClientResponseHead::FindHeader(const std::string& name) const {
    for (const auto& h : headers) {
        if (IEquals(h.name, name)) return &h.value;
    }
    return nullptr;
}

const std::string& HttpClientResponseHead::HeaderValue(const std::string& name) const {
    static const std::string empty;
    const auto* value = FindHeader(name);
    return value != nullptr ? *value : empty;
}

const char* HttpClientErrorToString(HttpClientError error) {
    switch (error) {
        case HttpClientError::kNone:            return "ok";
        case HttpClientError::kInvalidArgument: return "invalid argument";
        case HttpClientError::kInvalidUrl:      return "invalid url";
        case HttpClientError::kDnsFailed:       return "dns failed";
        case HttpClientError::kConnectFailed:   return "connect failed";
        case HttpClientError::kTlsInitFailed:   return "tls init failed";
        case HttpClientError::kTimeout:         return "timeout";
        case HttpClientError::kBadRequest:      return "bad request";
        case HttpClientError::kSendFailed:      return "send failed";
        case HttpClientError::kParseError:      return "parse error";
        case HttpClientError::kPeerClosed:      return "peer closed";
        case HttpClientError::kBodyOverflow:    return "body overflow";
        case HttpClientError::kAborted:         return "aborted";
        case HttpClientError::kUnknown:
        default:                                return "unknown";
    }
}

struct AsyncHttpClient::Impl : std::enable_shared_from_this<Impl> {
    struct PendingStart {
        bool valid{false};
        bool upload{false};
        HttpClientRequest request;
        Url url;
        std::string method;
        Callback callback;
    };

    HttpClientConfig config;

    std::mutex mutex;
    Callback callback;
    HttpClientError error{HttpClientError::kNone};
    std::string error_message;

    bool active{false};
    bool connecting{false};
    bool upload_mode{false};
    bool upload_finished{false};
    bool terminal{false};
    bool in_callback{false};

    PendingStart pending;
    bool pending_scheduled{false};

    HttpClientRequest request;
    Url url;
    std::string method;

    std::unique_ptr<AsyncTlsClient> tls;
    std::unique_ptr<AsyncClient> plain;
    net::ITransport* transport{nullptr};
    std::unique_ptr<HttpProtocol> protocol;

    // 建链回调是 C 函数指针 + void*，用 self 保活到 CloseInternal。
    std::shared_ptr<Impl> keepalive;

    ~Impl() { CloseInternal(); }

    void SetErrorLocked(HttpClientError err, std::string message) {
        error = err;
        error_message = std::move(message);
    }

    void SetError(HttpClientError err, std::string message) {
        std::lock_guard<std::mutex> lock(mutex);
        SetErrorLocked(err, std::move(message));
    }

    void ClearErrorLocked() {
        error = HttpClientError::kNone;
        error_message.clear();
    }

    static void ReadyThunk(void* ctx, net::ITransport* t) {
        auto* self = static_cast<Impl*>(ctx);
        self->OnReady(t);
    }

    static void FailThunk(void* ctx, err_t err) {
        auto* self = static_cast<Impl*>(ctx);
        self->OnConnectFailed(err);
    }

    bool Validate(const HttpClientRequest& req, bool upload, Url& out_url,
                  std::string& out_method) {
        if (req.url.empty()) {
            SetError(HttpClientError::kInvalidUrl, "empty url");
            return false;
        }
        if (!ParseUrl(req.url, out_url, /*allow_websocket=*/false)) {
            SetError(HttpClientError::kInvalidUrl, "invalid url: " + req.url);
            return false;
        }

        out_method = ToUpper(req.method);
        if (ParseMethod(out_method.data(), out_method.size()) == Method::kUnknown) {
            SetError(HttpClientError::kInvalidArgument,
                     "unsupported method: " + req.method);
            return false;
        }

        if (upload && req.body_mode != HttpClientBodyMode::kChunked) {
            SetError(HttpClientError::kInvalidArgument,
                     "BeginUpload requires HttpClientBodyMode::kChunked");
            return false;
        }
        if (!upload && req.body_mode == HttpClientBodyMode::kChunked) {
            SetError(HttpClientError::kInvalidArgument,
                     "chunked request must use BeginUpload");
            return false;
        }
        return true;
    }

    aw::HttpMessage BuildRequest() const {
        aw::HttpMessage req;
        req.is_request = true;
        req.method = aw::ParseMethod(method.data(), method.size());
        req.target = url.path;
        req.AddHeader("Host", url.host_header);

        if (request.body_mode == HttpClientBodyMode::kFixed) {
            req.AddHeader("Content-Length", std::to_string(request.body.size()));
            req.content_length = request.body.size();
            req.body_mode = BodyMode::kLength;
            req.body = request.body;
        } else if (request.body_mode == HttpClientBodyMode::kChunked) {
            req.body_mode = BodyMode::kChunked;
        }
        return req;
    }

    void ApplyCommonProtocolConfig() {
        if (!protocol) return;

        HttpLimits limits;
        limits.max_body = config.max_body_bytes;
        limits.max_aggregate = 0;
        protocol->SetLimits(limits);

        const int timeout = config.timeout_ms > 0 ? config.timeout_ms : 10000;
        protocol->SetRxTimeout(static_cast<uint16_t>(
            std::max(timeout, 1000) / 1000));

        for (const auto& h : request.headers) {
            protocol->SetHeader(h.name, h.value);
        }
        if (!config.keep_alive) {
            protocol->SetHeader("Connection", "close");
        }
    }

    bool ConnectAsync() {
        keepalive = shared_from_this();

        ip_addr_t addr{};
        if (!ResolveIPv4(url.host, addr)) {
            const auto err = HttpClientError::kDnsFailed;
            const std::string message = "dns failed: " + url.host;
            SetError(err, message);
            PostErrorAndClose(err, message);
            return false;
        }

        if (url.tls) {
            if (!EnsureTlsClient()) {
                const auto err = HttpClientError::kTlsInitFailed;
                const std::string message = "tls client init failed";
                SetError(err, message);
                PostErrorAndClose(err, message);
                return false;
            }

            const uint16_t hs = static_cast<uint16_t>(
                std::max(config.timeout_ms > 0 ? config.timeout_ms : 10000, 1000) / 1000);
            tls = std::make_unique<AsyncTlsClient>(url.host.c_str(), hs);
            tls->OnReady(&Impl::ReadyThunk, this);
            tls->OnFail(&Impl::FailThunk, this);
            tls->SetNoDelay(true);
            if (!tls->Connect(addr, url.port)) {
                const auto err = HttpClientError::kConnectFailed;
                const std::string message =
                    "tls connect rejected locally: " + url.host + ":" +
                    std::to_string(url.port);
                SetError(err, message);
                PostErrorAndClose(err, message);
                return false;
            }
        } else {
            plain = std::make_unique<AsyncClient>();
            plain->OnReady(&Impl::ReadyThunk, this);
            plain->OnFail(&Impl::FailThunk, this);
            plain->SetNoDelay(true);
            if (!plain->Connect(addr, url.port)) {
                const auto err = HttpClientError::kConnectFailed;
                const std::string message =
                    "tcp connect rejected locally: " + url.host + ":" +
                    std::to_string(url.port);
                SetError(err, message);
                PostErrorAndClose(err, message);
                return false;
            }
        }

        std::lock_guard<std::mutex> lock(mutex);
        connecting = true;
        return true;
    }

    void OnReady(net::ITransport* t) {
        if (t == nullptr) {
            OnConnectFailed(ERR_ARG);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!active || terminal) {
                return;
            }
            connecting = false;
            transport = t;
        }

        protocol = std::make_unique<HttpProtocol>(transport, /*owns=*/false);
        ApplyCommonProtocolConfig();

        aw::HttpMessage req = BuildRequest();
        auto self = shared_from_this();
        HttpProtocol::Callback cb = [self](const HttpProtocol::Event& ev) {
            self->HandleProtocolEvent(ev);
        };

        const bool upload = upload_mode;
        if (upload) {
            protocol->BeginUpload(req, std::move(cb));
        } else {
            protocol->Request(req, std::move(cb));
        }
    }

    void OnConnectFailed(err_t err) {
        const auto code = HttpClientError::kConnectFailed;
        const std::string message =
            "connect failed: " + url.host + ":" + std::to_string(url.port) +
            " (err=" + std::to_string(static_cast<int>(err)) + ")";
        SetError(code, message);
        PostErrorAndClose(code, message);
    }

    void PostErrorAndClose(HttpClientError err, const std::string& message) {
        AsyncHttpClientEvent ev;
        ev.type = AsyncHttpClientEvent::Type::kError;
        ev.error = err;
        ev.message = message;

        auto self = shared_from_this();
        const bool posted = PostToBackground([self, ev]() {
            self->EmitEvent(ev);
            self->CloseInternal();
        });
        if (!posted) {
            EmitEvent(ev);
            CloseInternal();
        }
    }

    void ToHead(const HttpProtocol::Event& src, AsyncHttpClientEvent& dst) const {
        dst.type = AsyncHttpClientEvent::Type::kHead;
        dst.head.status_code = src.head.status;
        dst.head.reason = src.head.reason;
        dst.head.headers = src.head.headers;
        dst.head.content_length = src.head.content_length;
        dst.head.keep_alive = src.head.keep_alive;
    }

    void HandleProtocolEvent(const HttpProtocol::Event& pev) {
        AsyncHttpClientEvent ev;
        switch (pev.type) {
            case HttpProtocol::Event::Type::kHead:
                ToHead(pev, ev);
                break;
            case HttpProtocol::Event::Type::kBody:
                ev.type = AsyncHttpClientEvent::Type::kBody;
                ev.data = pev.data;
                ev.len = pev.len;
                break;
            case HttpProtocol::Event::Type::kDone:
                ev.type = AsyncHttpClientEvent::Type::kDone;
                break;
            case HttpProtocol::Event::Type::kError: {
                ev.type = AsyncHttpClientEvent::Type::kError;
                ev.error = MapFailure(pev.failure);
                ev.message = HttpClientErrorToString(ev.error);
                SetError(ev.error, ev.message);
                break;
            }
        }
        EmitEvent(ev);
    }

    void EmitEvent(const AsyncHttpClientEvent& ev) {
        Callback cb;
        bool terminal = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = callback;
            terminal = ev.type == AsyncHttpClientEvent::Type::kDone ||
                       ev.type == AsyncHttpClientEvent::Type::kError;
            if (terminal) {
                this->terminal = true;
                active = false;
                connecting = false;
                upload_finished = true;
            }
        }

        if (cb) {
            in_callback = true;
            cb(ev);
            in_callback = false;
        }

        SchedulePendingOrClose(terminal);
    }

    void SchedulePendingOrClose(bool terminal) {
        bool need_post = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (pending.valid && !pending_scheduled) {
                pending_scheduled = true;
                need_post = true;
            }
        }

        auto self = shared_from_this();
        if (need_post) {
            PostToBackground([self]() {
                self->RunPendingStart();
            });
        } else if (terminal) {
            PostToBackground([self]() {
                self->CloseInternal();
            });
        }
    }

    void QueueStart(bool upload, const HttpClientRequest& req, const Url& parsed,
                    const std::string& method_value, Callback cb) {
        bool post_now = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.valid = true;
            pending.upload = upload;
            pending.request = req;
            pending.url = parsed;
            pending.method = method_value;
            pending.callback = std::move(cb);
            if (!in_callback && !pending_scheduled) {
                pending_scheduled = true;
                post_now = true;
            }
        }

        if (post_now) {
            auto self = shared_from_this();
            PostToBackground([self]() {
                self->RunPendingStart();
            });
        }
    }

    void RunPendingStart() {
        PendingStart start;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!pending.valid) {
                pending_scheduled = false;
                return;
            }
            start = std::move(pending);
            pending = {};
            pending_scheduled = false;
        }
        BeginPrepared(start.upload, start.request, start.url, start.method,
                      std::move(start.callback));
    }

    bool BeginPrepared(bool upload, const HttpClientRequest& req, const Url& parsed,
                       const std::string& method_value, Callback cb) {
        CloseInternal();
        {
            std::lock_guard<std::mutex> lock(mutex);
            ClearErrorLocked();
            callback = std::move(cb);
            request = req;
            url = parsed;
            method = method_value;
            active = true;
            connecting = false;
            upload_mode = upload;
            upload_finished = false;
            terminal = false;
        }
        return ConnectAsync();
    }

    bool Start(bool upload, const HttpClientRequest& req, Callback cb) {
        Url parsed;
        std::string method_value;
        if (!Validate(req, upload, parsed, method_value)) return false;

        bool defer = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            defer = in_callback || pending.valid;
        }

        if (defer) {
            QueueStart(upload, req, parsed, method_value, std::move(cb));
            return true;
        }
        return BeginPrepared(upload, req, parsed, method_value, std::move(cb));
    }

    bool WriteBody(const void* data, size_t len) {
        HttpProtocol* p = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!active || terminal || !upload_mode || upload_finished) return false;
            if (data == nullptr && len != 0) return false;
            p = protocol.get();
        }
        if (p == nullptr) return false;

        if (!p->WriteBody(data, len)) {
            SetError(HttpClientError::kSendFailed, "chunked write failed");
            return false;
        }
        return true;
    }

    bool EndBody() {
        HttpProtocol* p = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!active || terminal || !upload_mode || upload_finished) return false;
            p = protocol.get();
        }
        if (p == nullptr) return false;

        if (!p->EndBody()) {
            SetError(HttpClientError::kSendFailed, "chunked finish failed");
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        upload_finished = true;
        return true;
    }

    void Cancel() {
        const auto err = HttpClientError::kAborted;
        SetError(err, "canceled");
        AsyncHttpClientEvent ev;
        ev.type = AsyncHttpClientEvent::Type::kError;
        ev.error = err;
        ev.message = "canceled";
        PostErrorAndClose(err, "canceled");
    }

    void CloseInternal() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = false;
            connecting = false;
            upload_mode = false;
            upload_finished = true;
            terminal = true;
            pending = {};
            pending_scheduled = false;
        }

        protocol.reset();

        if (transport != nullptr) {
            transport->DataCallback(nullptr, nullptr);
            transport->DrainCallback(nullptr, nullptr);
            transport->ClosedCallback(nullptr, nullptr);
            transport->Close();
        }

        plain.reset();
        tls.reset();

        if (transport != nullptr) {
            delete transport;
            transport = nullptr;
        }

        keepalive.reset();
    }

    void ScheduleClose() {
        auto self = shared_from_this();
        PostToBackground([self]() {
            self->CloseInternal();
        });
    }
};

AsyncHttpClient::AsyncHttpClient(HttpClientConfig config)
    : impl_(std::make_shared<Impl>()) {
    impl_->config = std::move(config);
}

AsyncHttpClient::~AsyncHttpClient() {
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->ScheduleClose();
    } else {
        impl_->CloseInternal();
    }
}

void AsyncHttpClient::SetConfig(HttpClientConfig config) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->config = std::move(config);
}

HttpClientConfig AsyncHttpClient::GetConfig() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->config;
}

bool AsyncHttpClient::Start(const HttpClientRequest& request, Callback callback) {
    return impl_->Start(/*upload=*/false, request, std::move(callback));
}

bool AsyncHttpClient::BeginUpload(const HttpClientRequest& request, Callback callback) {
    return impl_->Start(/*upload=*/true, request, std::move(callback));
}

bool AsyncHttpClient::WriteBody(const void* data, size_t len) {
    return impl_->WriteBody(data, len);
}

bool AsyncHttpClient::EndBody() {
    return impl_->EndBody();
}

void AsyncHttpClient::Cancel() { impl_->Cancel(); }

void AsyncHttpClient::Close() {
    if (MyBackground::GetInstance().OnBackgroundThread()) {
        impl_->ScheduleClose();
    } else {
        impl_->CloseInternal();
    }
}

HttpClientError AsyncHttpClient::LastError() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->error;
}

std::string AsyncHttpClient::LastErrorMessage() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->error_message;
}

}  // namespace aw
