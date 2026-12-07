#ifndef ASYNCWEBSERVER_H_
#define ASYNCWEBSERVER_H_

#include "AsyncServer.h"
#include "../src/StringArray.h"
#include "../src/handler/AsyncCallbackWebHandler.h"
#include "../src/rewrite/AsyncWebRewrite.h"

class AsyncWebServer;
class AsyncWebServerRequest;
class AsyncWebServerResponse;
class AsyncWebHeader;
class AsyncWebParameter;
class AsyncWebRewrite;
class AsyncWebHandler;
class AsyncStaticWebHandler;
class AsyncCallbackWebHandler;
class AsyncResponseStream;

// 二进制/文本文件嵌入（gzip 版 404 页面）
extern const char page404_gz[]     asm("_binary_404_html_gz_start");
extern const char page404_gz_end[] asm("_binary_404_html_gz_end");

// 长度用函数而不是变量：跨 TU 只有一个定义，且零开销
inline size_t page404_gz_len() {
    return static_cast<size_t>(page404_gz_end - page404_gz);
}


class AsyncWebServer {
public:
    AsyncWebServer(uint16_t port);
    ~AsyncWebServer();

    /// @brief 把服务器切换成 HTTPS（TLS 服务端）
    /// @param cert_pem 服务端证书链（PEM，NUL 结尾，可含多级）
    /// @param key_pem  服务端私钥（PEM，NUL 结尾）
    /// @param tx_capacity 每连接明文待发缓冲（默认使用MyTLS配置）
    /// @return false 表示证书/私钥解析失败，可用 TlsServer::LastError() 查看原因
    /// @note 必须在 begin() 之前调用；端口通常改用 443
    bool enableTls(size_t tx_capacity = 0, const char* cert_pem = nullptr,
                     const char* key_pem = nullptr);
    bool isTls() const { return tls_enabled_; }

    void begin() {
        server_.SetNoDelay(true);
        server_.Begin();
    }
    void end() {
        server_.End();
    }
    void reset() {
        rewrites_.free();
        handlers_.free();
        if (defaultHandler_) {
            defaultHandler_->onRequest(nullptr);
            defaultHandler_->onUpload(nullptr);
            defaultHandler_->onBody(nullptr);
        }
        server_.OnAccept(nullptr, nullptr);
    }

    AsyncWebRewrite& addRewrite(AsyncWebRewrite* rewrite);
    bool removeRewrite(AsyncWebRewrite* rewrite);
    AsyncWebRewrite& rewrite(const char* from, const char* to); 

    AsyncWebHandler& addHandler(AsyncWebHandler* handler);
    bool removeHandler(AsyncWebHandler* handler);

    AsyncCallbackWebHandler& on(const char* uri, ArRequestHandlerFunction onReq);
    AsyncCallbackWebHandler& on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq);
    AsyncCallbackWebHandler& on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq, ArUploadHandlerFunction onUpload);
    AsyncCallbackWebHandler& on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq, ArUploadHandlerFunction onUpload, ArBodyHandlerFunction onBody);

    AsyncStaticWebHandler& serveStatic(const char* uri, const char* path, const char* cache_ctrl);

    void onNotFound(ArRequestHandlerFunction fn);
    void onFileUpload(ArUploadHandlerFunction fn);
    void onRequestBody(ArBodyHandlerFunction fn);


protected:
    friend class AsyncWebServerRequest;

    void internalHandleDisconnect(AsyncWebServerRequest* req);
    void internalAttachHandler(AsyncWebServerRequest* req);
    void internalRewriteRequest(AsyncWebServerRequest* req);

    AsyncServer     server_;                            // 异步TCP服务器
    LinkedList<AsyncWebRewrite*>    rewrites_;          // URL重写规则链
    LinkedList<AsyncWebHandler*>    handlers_;          // 处理器链
    AsyncCallbackWebHandler*        defaultHandler_;    // 默认处理器（处理未被处理器链匹配项）
    bool                            tls_enabled_{false};// 是否走 TLS（enableTls 后置位）
};

#endif