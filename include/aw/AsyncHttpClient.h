#ifndef AW_ASYNC_HTTP_CLIENT_H_
#define AW_ASYNC_HTTP_CLIENT_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "aw/HttpTypes.h"

namespace aw {

    /// @brief 高层 HTTP 客户端错误码
    enum class HttpClientError : uint8_t {
        kNone = 0,
        kInvalidArgument,
        kInvalidUrl,
        kDnsFailed,
        kConnectFailed,
        kTlsInitFailed,
        kTimeout,
        kBadRequest,
        kSendFailed,
        kParseError,
        kPeerClosed,
        kBodyOverflow,
        kAborted,
        kUnknown,
    };

    const char* HttpClientErrorToString(HttpClientError error);

    /// @brief 请求体模式
    ///
    /// kNone:     不发送请求体；
    /// kFixed:    用 Content-Length 发送完整请求体；
    /// kChunked:  用 Transfer-Encoding: chunked 流式上传。
    enum class HttpClientBodyMode : uint8_t {
        kNone = 0,
        kFixed,
        kChunked,
    };

    /// @brief 单次请求描述
    ///
    /// 同步门面和未来的其它门面都可以复用这个结构；当前组件只提供异步门面。
    struct HttpClientRequest {
        std::string method{"GET"};
        std::string url;
        std::vector<Header> headers;
        HttpClientBodyMode body_mode{HttpClientBodyMode::kNone};
        std::string body;
    };

    /// @brief 响应头快照
    /// @note body 不放在这里；响应体始终通过事件流式交付。
    struct HttpClientResponseHead {
        int status_code{0};
        std::string reason;
        std::vector<Header> headers;
        uint64_t content_length{0};
        bool keep_alive{false};

        const std::string* FindHeader(const std::string& name) const;
        const std::string& HeaderValue(const std::string& name) const;
    };

    /// @brief 客户端配置
    struct HttpClientConfig {
        /// @brief 单次接收空闲超时（毫秒）
        int timeout_ms{10000};
        /// @brief 允许的最大响应 Content-Length
        uint64_t max_body_bytes{64ull * 1024 * 1024};
        /// @brief 内部最多缓冲多少 body（仅用于异步事件调度，客户端不聚合完整响应）
        size_t max_buffered_bytes{256 * 1024};
        /// @brief true 时不在请求里加 Connection: close，且响应结束后保留连接供下一条复用
        bool keep_alive{false};
        /// @brief 空闲连接保活时长（毫秒）；到期后自动关闭。0 = 永不回收（谨慎使用）
        /// @note keep_alive=false 时本字段无效。
        int keep_alive_idle_ms{5000};
    };

    /// @brief 异步 HTTP 客户端事件
    struct AsyncHttpClientEvent {
        enum class Type : uint8_t {
            kHead,
            kBody,
            kDone,
            kError,
        };

        Type type{Type::kDone};

        /// kHead
        HttpClientResponseHead head;

        /// kBody：data 只在回调期间有效，不能持有
        const uint8_t* data{nullptr};
        size_t len{0};

        /// kError
        HttpClientError error{HttpClientError::kNone};
        std::string message;
    };

    /// @brief 高层异步 HTTP/1.1 客户端
    ///
    /// 职责：URL 解析 → DNS → TCP/TLS 建链 → 请求/响应 → 超时/错误 → 关闭。
    /// 协议编解码由底层 aw::HttpProtocol 完成；本类只做 request-oriented 门面。
    ///
    /// 【线程模型】
    ///   - Start()/BeginUpload()/WriteBody()/EndBody()/Cancel() 都不阻塞；
    ///   - 回调在 MyBackground 线程执行；
    ///   - 可以在 MyBackground 线程里直接调用本类 API。
    class AsyncHttpClient {
    public:
        using Event = AsyncHttpClientEvent;
        using Callback = std::function<void(const Event&)>;

        explicit AsyncHttpClient(HttpClientConfig config = {});
        ~AsyncHttpClient();

        AsyncHttpClient(const AsyncHttpClient&)            = delete;
        AsyncHttpClient& operator=(const AsyncHttpClient&) = delete;

        void SetConfig(HttpClientConfig config);
        HttpClientConfig GetConfig() const;

        /// @brief 发起无 body / 固定 body 请求，立即返回
        /// @note body 通过回调的 kBody 事件流式交付
        bool Start(const HttpClientRequest& request, Callback callback);

        /// @brief 发起 chunked 上传，立即返回
        /// @note 后续用 WriteBody()/EndBody() 推数据；响应头/响应体仍走回调
        bool BeginUpload(const HttpClientRequest& request, Callback callback);

        /// @brief chunked 上传：发送一块 body
        bool WriteBody(const void* data, size_t len);

        /// @brief chunked 上传：发送终止块
        bool EndBody();

        /// @brief 取消当前请求；会产生 kError(kAborted) 回调
        void Cancel();

        /// @brief 关闭连接并回收；可重复调用
        void Close();

        /// @brief 底层连接是否仍可复用（纯查询，不产生副作用）
        /// @note 建议在 MyBackground 线程调用；跨线程查询只作参考。
        bool Reusable() const;

        HttpClientError LastError() const;
        std::string LastErrorMessage() const;

    private:
        struct Impl;
        std::shared_ptr<Impl> impl_;
    };

}  // namespace aw

#endif  // AW_ASYNC_HTTP_CLIENT_H_
