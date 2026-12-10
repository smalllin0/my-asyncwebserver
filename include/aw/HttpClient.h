#ifndef AW_HTTP_CLIENT_H_
#define AW_HTTP_CLIENT_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "aw/HttpMessage.h"
#include "aw/HttpParser.h"
#include "ITransport.h"

namespace aw {

    using net::ITransport;

    /// @brief HTTP/1.1 客户端会话（跑在任意 ITransport 上）
    ///
    /// 【与 my-asynctcp 的分工】
    ///   建链（TCP / TLS）由 AsyncClient + TlsClientStage 负责，成功时交出
    ///   net::ITransport*；本类从那一刻接手，只做"写请求 / 解响应 / 回调"。
    ///   它不认识 socket、pcb、扫描任务，所以能在宿主机上用内存 transport 做单测。
    ///
    /// 【线程模型】
    ///   - Data / Closed 回调都来自持有 transport 的那条后台线程；
    ///   - Get/Post/Request/Abort 可在任意线程调用，busy_ 用原子交换互斥；
    ///   - 回调里可以直接发下一条请求：Finish() 会把响应移出成员再交付。
    ///
    /// 【连接复用（keep-alive）】
    ///   Finish(true) 不关连接 —— HTTP/1.1 默认复用。三种情况必须重建 transport：
    ///     1. 响应带 `Connection: close`（见 Response::keep_alive = false）；
    ///     2. 对端或本端把连接关了（ClosedCallback → Finish(false)）；
    ///     3. 上一次 Append 失败（发送侧已不可用）。
    ///   下一条请求前用 Reusable() 判断；为 false 就换一条 transport 重开对象。
    class HttpClient {
    public:
        /// @brief HTTP 响应
        struct Response {
            int16_t             status{0};          // 状态码
            std::string         reason;             // 状态码描述
            std::vector<Header> headers;            // 响应头
            std::string         body;               // body
            bool                truncated{false};   // body 超过 limits().max_aggregate
            bool                keep_alive{true};   // 是否允许复用连接

            const std::string* FindHeader(const char* name) const;
            const std::string& HeaderValue(const char* name) const;
        };

        /// @brief 请求完成回调：ok=false 表示发送/解析失败，此时 r 为默认值
        using Callback = std::function<void(bool ok, const Response&)>;

        /// @param transport 由调用方提供；owns_transport=true 时本对象析构会 delete 它
        /// @note owns 只负责销毁包装，不负责"关连接"的时机 —— 析构里会先 Close()
        ///       再 delete，但真正的回收（等对端、等发送池）仍由 AsyncClient::End() 完成。

        /// @brief 创建 HTTP 客户端
        /// @param transport 传输层对象
        /// @param owns_transport 是否由本层管理 transport 的生命周期
        HttpClient(ITransport* transport, bool owns_transport = false);
        ~HttpClient();

        HttpClient(const HttpClient&)            = delete;
        HttpClient& operator=(const HttpClient&) = delete;

        /// @brief 改解析限额（内部解析器会按新限额重置）
        void SetLimits(const HttpLimits& limits);
        /// @brief 加一个"每条请求都携带"的头
        void SetHeader(std::string name, std::string value);

        /// @brief 接收空闲超时（秒），默认 10；0 = 不设（不建议）
        /// @note 透传给 ITransport::SetRxTimeout。HTTP 客户端必须设：ITransport 的
        ///       默认值是 0（永不超时），服务端不回包就会一直挂着，连 ClosedCallback
        ///       都等不到。
        void SetRxTimeout(uint16_t seconds) {
            rx_timeout_s_ = seconds;
            if (transport_ && !transport_dead_.load(std::memory_order_acquire)) {
                transport_->SetRxTimeout(seconds);
            }
        }

        void Get(const std::string& host, const std::string& path, Callback cb);
        void Post(const std::string& host, const std::string& path,
                const std::string& content_type, const std::string& body, Callback cb);

        /// @brief 完全自定义请求
        /// @note 只拷贝有效头（[0, HeaderCount())），req 里的残留槽位不会被带过来
        void Request(const HttpMessage& req, Callback cb);

        /// @brief 中止：摘回调 + 半关闭连接。**不看 busy_**，任何时候调都生效
        void Abort();

        /// @brief 是否有请求正在处理
        bool Busy() const { return busy_.load(std::memory_order_acquire); }

        /// @brief 还能不能再发一条（false = 这条 transport 已经不能用了）
        bool Reusable() const;

        /// @brief 底层字节流（查对端地址、改超时、交给别的会话前先确认）
        ITransport* Transport() const { return transport_; }

    private:
        bool Begin();
        /// @brief 用 request_ 里已经填好的内容发出去（调用前必须 Begin 成功）
        void Send(Callback cb);
        /// @brief 填 request_ 的起始行（复用槽位，不分配）
        void PrepareRequest(Method m, const std::string& target);
        /// @brief 追加一块并冲刷（kWriteCopy，底层会拷一份）
        bool AppendData(const void* data, size_t len);
        void CloseTransport();
        void CleanupCallbacks();
        void ResetResponse();

        void OnData(const uint8_t* data, size_t len);
        void Drive(HttpParser::Result r);
        void Finish(bool ok);

        static void DataThunk(void* ctx, const uint8_t* data, size_t len);
        static void ClosedThunk(void* ctx);

        ITransport*         transport_{nullptr};    // 传递层对象
        bool                owns_{false};           // 是否负责管理 传递层对象 生命周期
        std::atomic<bool>   transport_dead_{false}; // 底层已回收
        std::atomic<bool>   busy_{false};           // 是否有一条请求正在处理
        std::atomic<bool>   reusable_{true};        // 连接还能不能复用

        HttpParser          parser_;            // Http 解析器
        HttpLimits          limits_{};          // Http 解析限制
        HttpMessage         request_;           // 复用的请求对象（槽位容量留给下一条）
        std::string         head_;              // 复用的请求头缓冲（keep-alive 稳态零分配）
        std::vector<Header> extra_headers_;     // 额外的头部
        Response            response_;          // 收到的响应
        Callback            callback_;          // 响应的处理回调
        uint16_t            rx_timeout_s_{10};  // 超时
    };

}  // namespace aw

#endif  // AW_HTTP_CLIENT_H_
