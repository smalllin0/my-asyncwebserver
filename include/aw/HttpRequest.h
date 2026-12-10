#ifndef AW_HTTP_REQUEST_H_
#define AW_HTTP_REQUEST_H_

#include <cstdint>
#include <string>

#include "aw/HttpMessage.h"
#include "aw/HttpResponse.h"
#include "ITransport.h"

namespace aw {

    using net::ITransport;

    class HttpServer;
    class HttpSession;
    class WebSocketServer;

    /// @brief 交给业务回调的请求视图
    ///   1. 只读查询：方法 / URL / 头 / 参数 / body；
    ///   2. 认证；
    ///   3. 发响应（响应对象由调用方 new，Send 之后所有权归框架）。
    /// @note 由会话持有并复用（Init 重新绑定），所以调用方不得跨请求保存指针。
    class HttpRequest {
    public:
        HttpRequest() = default;

        void Init(HttpServer* server, HttpSession* session, const HttpMessage* msg);
        void Reset();

        // ---------- 基础信息 ----------
        const HttpMessage& Message() const { return *msg_; }
        /// @brief 供重写规则改 path / 追加参数；业务代码不要用
        HttpMessage&  MutableMessage() { return *const_cast<HttpMessage*>(msg_); }
        Method        method() const { return msg_->method; }
        const char*   methodName() const { return MethodName(msg_->method); }
        /// @brief 获取请求版本
        Version       version() const { return msg_->version; }
        bool          isTls() const;
        /// @brief 是否升级为 WebSocket
        bool          isUpgrade() const { return msg_->upgrade_websocket; }
        /// @brief 获取请求 URL
        const std::string& url() const { return msg_->path; }
        /// @brief 获取请求路径
        const std::string& path() const { return msg_->path; }
        /// @brief 获取请求参数
        const std::string& query() const { return msg_->query; }
        /// @brief 获取请求 body
        const std::string& body() const { return msg_->body; }
        /// @brief body是否分块传输
        bool          bodyTruncated() const { return !msg_->aggregated; }

        uint32_t peerIp() const;
        uint16_t peerPort() const;

        // ---------- 头 ----------

        /// @brief 获取请求头的值
        const std::string& header(const char* name) const { return msg_->HeaderValue(name); }
        /// @brief 获取请求头的值
        const std::string& header(const std::string& name) const { return msg_->HeaderValue(name.c_str()); }
        /// @brief 判断是否有某个头
        bool               hasHeader(const char* name) const { return msg_->HasHeader(name); }
        /// @brief 获取请求头的个数
        size_t             headerCount() const { return msg_->HeaderCount(); }
        /// @brief 获取第 i 个请求头的值
        const Header&      headerAt(size_t i) const { return msg_->HeaderAt(i); }

        // ---------- 参数（query + form） ----------

        /// @brief 获取Http报文中参数的个数
        size_t             paramCount() const { return msg_->params.size(); }
        /// @brief 获取Http报文中的第i个参数
        const Param&       paramAt(size_t i) const { return msg_->ParamAt(i); }
        /// @brief 获取Http报文中的参数值
        const std::string& arg(const std::string& name) const { return msg_->Arg(name); }
        /// @brief 获取Http报文中的参数值
        const std::string& arg(const char* name) const { return msg_->Arg(std::string(name)); }
        /// @brief 判断Http报文是否包含参数
        bool               hasArg(const char* name) const { return msg_->HasArg(std::string(name)); }

        // ---------- 认证 ----------
        bool Authenticate(const char* username, const char* password, const char* realm = nullptr, bool password_is_hash = false);
        void RequestAuthentication(const char* realm = nullptr, bool digest = true);

        // ---------- 响应 ----------
        /// @brief 发送响应；response 为 nullptr 时回 500
        void Send(HttpResponse* response);
        void Send(int16_t code, std::string content_type = "", std::string body = "");
        void SendChunked(std::string content_type, BodyFiller filler);
        void SendFile(std::string path, std::string content_type = "", bool download = false);
        /// @brief 发送常量区数据（PROGMEM/rodata）
        void SendBuffer(int16_t code, std::string content_type, const void* data, size_t len,
                        const char* content_encoding = nullptr);
        /// @brief 用常驻内存（flash 资源 / 静态数组）当 body，零拷贝
        /// @warning data 必须在响应结束前一直有效（rodata、静态数组），不能是临时缓冲
        void SendStatic(int16_t code, std::string content_type, const void* data, size_t len,
                        const char* content_encoding = nullptr);
        void Redirect(std::string location, int16_t code = 302);

        /// @brief 把当前连接升级为 WebSocket；headers 里应含 Sec-WebSocket-Accept
        void Upgrade(std::vector<Header> headers, WebSocketServer* target);

        // ---------- 会话内部使用 ----------
        ITransport& Transport();
        void        Flush();
        bool        ResponseStarted() const { return response_ != nullptr; }
        void        ResponseDone(HttpResponse* resp);
        void        UpgradeDone(HttpResponse* resp);
        /// @brief 连接已断：丢弃没发完的响应，避免泄漏
        void        AbortPending();

    private:
        HttpServer*         server_{nullptr};       // 所属服务器
        HttpSession*        session_{nullptr};      // 所属会话
        const HttpMessage*  msg_{nullptr};          // 请求消息
        HttpResponse*       response_{nullptr};     // 响应消息
    };

}  // namespace aw

#endif  // AW_HTTP_REQUEST_H_
