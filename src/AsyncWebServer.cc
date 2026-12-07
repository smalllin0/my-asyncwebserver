#include "AsyncWebServer.h"
#include "../src/request/RequestPool.h"
#include "../src/request/AsyncWebServerRequest.h"
#include "../src/rewrite/AsyncWebRewrite.h"
#include "../src/handler/AsyncWebHandler.h"
#include "../src/handler/AsyncCallbackWebHandler.h"
#include "my_tls.h"
#include <atomic>
#include <cstring>

#define TAG "AsyncWebServer"


AsyncWebServer::AsyncWebServer(uint16_t port)
    : server_(IPADDR4_INIT(0), port)
    , rewrites_(LinkedList<AsyncWebRewrite*>([](AsyncWebRewrite* rewrite){ delete rewrite; }))
    , handlers_(LinkedList<AsyncWebHandler*>([](AsyncWebHandler* handler){ delete handler; }))
{
    defaultHandler_ = new AsyncCallbackWebHandler();
    if (defaultHandler_ == nullptr) {
        ESP_LOGE(TAG, "创建通用处理器失败");
        return;
    }
    server_.OnAccept([](void* server, AsyncConnection* client){
            if (client == nullptr) {
                return;
            }
            auto* self = reinterpret_cast<AsyncWebServer*>(server);

            auto* req = RequestPool::GetInstance().Acquire();
            if (!req) {
                client->Close();
                return;
            }

            if (!self->tls_enabled_) {
                client->SetRxTimeout(5);
                req->init(self, client);
                return;
            }

            // HTTPS：先包一层 TLS，再交给请求对象（请求持有 TLS 的所有权）
            auto& tls_server = TlsServer::GetInstance();
            auto* tls = tls_server.Accept(client, false);
            if (tls == nullptr) {
                ESP_LOGE(TAG, "TLS 升级失败: %s", tls_server.LastError());
                RequestPool::GetInstance().Release(req);
                client->Close();
                return;
            }
            // 空闲窗口从 10s 收到 3s：握手本身只要 ~0.5s（含排队的极值也就 1s 出头），
            // 10s 只会让"建了连接不发数据"的预连接长时间占着 28KB，把堆吃光。
            client->SetRxTimeout(3);
            req->initTls(self, tls);
        },
        this
    );
   
    RequestPool::GetInstance();
}

AsyncWebServer::~AsyncWebServer()
{
    reset();
    end();
    if (defaultHandler_) {
        delete defaultHandler_;
    }
}

bool AsyncWebServer::enableTls(size_t tx_capacity, const char* cert_pem, const char* key_pem)
{
    if (tls_enabled_) return true;
    
    if (!cert_pem || !key_pem) {
        cert_pem = default_cert_pem;
        key_pem  = default_key_pem;
    }

    TlsServerConfig cfg{};
    cfg.cert_pem    = cert_pem;
    cfg.key_pem     = key_pem;
    cfg.tx_capacity = tx_capacity;

    auto& tls_server = TlsServer::GetInstance();
    if (!tls_server.Begin(cfg)) {
        ESP_LOGE(TAG, "enableTls 失败: %s", tls_server.LastError());
        return false;
    }

    tls_enabled_ = true;
    ESP_LOGI(TAG, "HTTPS 已启用（证书 %u 字节）",
             static_cast<unsigned>(strlen(cert_pem)));
    return true;
}

/// @brief 添加URL重写规则
AsyncWebRewrite& AsyncWebServer::addRewrite(AsyncWebRewrite* rewrite)
{
    rewrites_.add(rewrite);
    return *rewrite;
}

/// @brief 删除URL重写规则
bool AsyncWebServer::removeRewrite(AsyncWebRewrite* rewrite)
{
    return rewrites_.remove(rewrite);
}

AsyncWebRewrite& AsyncWebServer::rewrite(const char* from, const char* to)
{
    return addRewrite(new AsyncWebRewrite(from, to));
}

/// @brief 添加处理器
AsyncWebHandler& AsyncWebServer::addHandler(AsyncWebHandler* handler) 
{
    handlers_.add(handler);
    return *handler;
}

/// @brief 删除处理器
bool AsyncWebServer::removeHandler(AsyncWebHandler* handler) 
{
    return handlers_.remove(handler);
}

/// @brief 注册HTTP路由
/// @param uri 监听路径
/// @param onReq 主请求处理回调
AsyncCallbackWebHandler& AsyncWebServer::on(const char* uri, ArRequestHandlerFunction onReq)
{
    auto* handler = new AsyncCallbackWebHandler();
    handler->setUri(uri);
    handler->onRequest(onReq);
    addHandler(handler);
    return *handler;
}

/// @brief 注册HTTP路由
/// @param uri 监听URI路径
/// @param method 允许的HTTP方法组合（如GET|POST）
/// @param onReq 主请求处理回调
AsyncCallbackWebHandler& AsyncWebServer::on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq)
{
    auto* handler = new AsyncCallbackWebHandler();
    handler->setUri(uri);
    handler->setMethod(method);
    handler->onRequest(onReq);
    addHandler(handler);
    return *handler;
}

/// @brief 注册HTTP路由
/// @param uri 监听URI路径
/// @param method 允许的HTTP方法组合（如GET|POST）
/// @param onReq 主请求处理回调
/// @param onUpload 文件上传处理回调
AsyncCallbackWebHandler& AsyncWebServer::on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq, ArUploadHandlerFunction onUpload)
{
    auto* handler = new AsyncCallbackWebHandler();
    handler->setUri(uri);
    handler->setMethod(method);
    handler->onRequest(onReq);
    handler->onUpload(onUpload);
    addHandler(handler);
    return *handler;
}

/// @brief 注册HTTP路由
/// @param uri 监听URI路径
/// @param method 允许的HTTP方法组合（如GET|POST）
/// @param onReq 主请求处理回调
/// @param onUpload 文件上传处理回调
/// @param onBody 原始POST body流式处理回调
AsyncCallbackWebHandler& AsyncWebServer::on(const char* uri, WebRequestMethodComposite method, ArRequestHandlerFunction onReq, ArUploadHandlerFunction onUpload, ArBodyHandlerFunction onBody)
{
    auto* handler = new AsyncCallbackWebHandler();
    handler->setUri(uri);
    handler->setMethod(method);
    handler->onRequest(onReq);
    handler->onUpload(onUpload);
    handler->onBody(onBody);
    addHandler(handler);
    return *handler;
}

/// @brief 提供静态文件服务
/// @param uri 监听URI路径
/// @param path 文件系统中的实际目录
/// @param cache_ctrl HTTP响应头中Cache-Contrl的值（如"max-age=3600",可为nullptr）
AsyncStaticWebHandler& AsyncWebServer::serveStatic(const char* uri, const char* path, const char* cache_ctrl)
{
    auto* handler = new AsyncStaticWebHandler(uri, path, cache_ctrl);
    addHandler(handler);
    return *handler;
}

/// @brief 设置未匹配路径时的默认处理器
/// @param fn 默认处理回调
void AsyncWebServer::onNotFound(ArRequestHandlerFunction fn)
{
    defaultHandler_->onRequest(fn);
}

/// @brief 设置无指定文件上传接口匹配时的默认处理回调
void AsyncWebServer::onFileUpload(ArUploadHandlerFunction fn)
{
    defaultHandler_->onUpload(fn);
}

/// @brief 设置未匹配指定路由的原始body的默认POST/PUT请求解析器
void AsyncWebServer::onRequestBody(ArBodyHandlerFunction fn)
{
    defaultHandler_->onBody(fn);
}


/// @brief 检查请求是否匹配重写规则，匹配时进行重写
void AsyncWebServer::internalRewriteRequest(AsyncWebServerRequest* req)
{
    for (const auto& rewrite : rewrites_) {
        if (rewrite->match(req)) {
            req->url_ = rewrite->toUrl();
            auto params = rewrite->params();
            req->addGetParams(params.c_str(), params.c_str() + params.length());
        }
    }
}

///  @brief 为请求绑定合适的处理器
void AsyncWebServer::internalAttachHandler(AsyncWebServerRequest* req)
{
    for (const auto& handler : handlers_) {
        if (handler->filter(req) && handler->canHandle(req)) {
            req->handler_ = handler;
            return;
        }
    }
    req->addInterestingHeader("ANY");
    req->handler_ = defaultHandler_;
}

/// @brief 处理客户端断开连接的情况
void AsyncWebServer::internalHandleDisconnect(AsyncWebServerRequest* req)
{
    if (req != nullptr) {
        req->client()->Close();
    }
}