#include "aw/HttpRequest.h"

#include <cstring>
#include <strings.h>

#include "HttpSession.h"
#include "aw/HttpServer.h"
#include "WebAuthentication.h"

namespace aw {

    /// @brief 初始化请求对象
    void HttpRequest::Init(HttpServer* server, HttpSession* session, const HttpMessage* msg) 
    {
        server_    = server;
        session_   = session;
        msg_       = msg;
        response_  = nullptr;
    }

    /// @brief 重置请求对象
    void HttpRequest::Reset() 
    {
        server_   = nullptr;
        session_  = nullptr;
        msg_      = nullptr;
        response_ = nullptr;
    }

    /// @brief 放弃请求（删除响应）
    void HttpRequest::AbortPending() 
    {
        // 连接已经断了，不删永久泄漏
        delete response_;
        response_ = nullptr;
    }

    /// @brief 底层是否为 TLS
    bool HttpRequest::isTls() const 
    {
        return session_ && session_->Transport().IsTls();
    }

    /// @brief 远端IP (网络字节序)
    uint32_t HttpRequest::peerIp() const { return session_ ? session_->PeerIp() : 0; }

    /// @brief 远端端口
    uint16_t HttpRequest::peerPort() const { return session_ ? session_->PeerPort() : 0; }

    /// @brief 获取字节流抽象（传输接口）
    ITransport& HttpRequest::Transport() { return session_->Transport(); }

    /// @brief 将数据推送到 Lwip 
    void HttpRequest::Flush() 
    {
        if (session_) session_->Flush();
    }

    /// @brief 对请求进行认证
    bool HttpRequest::Authenticate(const char* username, const char* password, const char* realm, bool password_is_hash) 
    {
        if (!username || !password) return false;
        const std::string& auth = msg_->HeaderValue("Authorization");
        if (auth.size() < 7) return false;

        if (strncasecmp(auth.c_str(), "Basic ", 6) == 0) {
            return CheckBasic(auth.c_str() + 6, username, password);
        }
        if (strncasecmp(auth.c_str(), "Digest ", 7) == 0) {
            return CheckDigest(auth.c_str() + 7, methodName(), username, password, realm, password_is_hash);
        }
        return false;
    }

    /// @brief 添加认证头
    void HttpRequest::RequestAuthentication(const char* realm, bool digest) {
        auto* response = new BasicResponse(401, "text/plain", "");
        if (digest) {
            response->AddHeader("WWW-Authenticate", "Digest " + RequestDigestChallenge(realm));
        } else {
            std::string value = "Basic realm=\"";
            value += (realm && *realm) ? realm : "Login Required";
            value += "\"";
            response->AddHeader("WWW-Authenticate", value);
        }
        response->SetKeepAlive(false);
        Send(response);
    }

    /// @brief 发送响应数据
    void HttpRequest::Send(HttpResponse* response) 
    {
        if (!response) {
            Send(500, "text/plain", "Internal Server Error");
            return;
        }
        if (response_ != nullptr || session_ == nullptr) {
            delete response;
            return;
        }
        if (!response->Valid()) {
            delete response;
            Send(500, "text/plain", "Internal Server Error");
            return;
        }
        response_ = response;
        // 声明"我在写"：客户端先 FIN 时传输层要等这份响应发完再收尾，
        // 否则 k_Closing 会抢在 ResponseDone 之前把连接关掉
        session_->Transport().SetTxActive(true);
        response->Begin(*this);
    }

    /// @brief 发送响应数据：字符串形式
    void HttpRequest::Send(int16_t code, std::string content_type, std::string body) 
    {
        Send(new BasicResponse(code, std::move(content_type), std::move(body)));
    }

    /// @brief 发送响应数据：分块传输
    /// @param content_type 
    /// @param filler 
    void HttpRequest::SendChunked(std::string content_type, BodyFiller filler) 
    {
        Send(new StreamResponse(std::move(content_type), 0, std::move(filler)));
    }

    /// @brief 发送响应数据：文件形式
    /// @param path 
    /// @param content_type 
    /// @param download 
    void HttpRequest::SendFile(std::string path, std::string content_type, bool download) 
    {
        auto* response = new FileResponse(std::move(path), std::move(content_type), download);
        if (!response->Valid()) {
            delete response;
            Send(404, "text/plain", "Not Found");
            return;
        }
        Send(response);
    }

    void HttpRequest::SendBuffer(int16_t code, std::string content_type, const void* data, size_t len, const char* content_encoding) 
    {
        auto* response =
            new BasicResponse(code, std::move(content_type), std::string(static_cast<const char*>(data), len));
        if (content_encoding) response->AddHeader("Content-Encoding", content_encoding);
        Send(response);
    }

    /// @brief 发送响应数据：静态数据
    void HttpRequest::SendStatic(int16_t code, std::string content_type, const void* data, size_t len, const char* content_encoding) 
    {
        if (!data || len == 0) {
            Send(code, std::move(content_type), std::string());
            return;
        }
        auto* response = new StaticResponse(code, data, len);
        response->SetContentType(std::move(content_type));
        if (content_encoding) response->AddHeader("Content-Encoding", content_encoding);
        Send(response);
    }

    /// @brief 请求重定向
    void HttpRequest::Redirect(std::string location, int16_t code) 
    {
        auto* response = new BasicResponse(code, "text/plain", "");
        response->AddHeader("Location", std::move(location));
        Send(response);
    }

    /// @brief 请求升级
    void HttpRequest::Upgrade(std::vector<Header> headers, WebSocketServer* target) 
    {
        if (session_) session_->SetUpgradeTarget(target);
        Send(new UpgradeResponse(std::move(headers)));
    }

    void HttpRequest::ResponseDone(HttpResponse* resp) 
    {
        if (resp != response_) {   // 不是当前响应（重复发送的产物），直接丢弃
            delete resp;
            return;
        }
        response_ = nullptr;
        HttpSession* s = session_;
        if (s) s->ResponseDone(resp);
    }

    void HttpRequest::UpgradeDone(HttpResponse* resp) 
    {
        if (resp != response_) {
            delete resp;
            return;
        }
        response_ = nullptr;
        HttpSession* s = session_;
        if (s) s->UpgradeDone(resp);
    }

}  // namespace aw
