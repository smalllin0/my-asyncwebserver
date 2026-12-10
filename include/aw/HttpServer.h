#ifndef AW_HTTP_SERVER_H_
#define AW_HTTP_SERVER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "AsyncServer.h"
#include "aw/HttpHandler.h"
#include "aw/HttpMessage.h"
#include "aw/HttpRequest.h"

namespace aw {

    class HttpSession;
    class StaticHandler;

    /// @brief 回调路由处理器
    class CallbackHandler : public HttpHandler {
    public:
        using RouterFn = std::function<void(HttpRequest&)>;

        CallbackHandler(std::string uri, uint8_t method_mask);
        ~CallbackHandler() override;

        /// @brief 设置支持的方法
        void SetMethod(uint8_t mask) { method_mask_ = mask; }
        /// @brief 设置请求回调
        void OnRequest(RouterFn fn) { on_request_ = std::move(fn); }
        /// @brief 设置上传回调
        void OnUpload(UploadFn fn) { on_upload_ = std::move(fn); }
        /// @brief 设置请求体回调
        void OnBody(BodyFn fn) { on_body_ = std::move(fn); }

        bool CanHandle(HttpRequest& req) override;
        void HandleRequest(HttpRequest& req) override;
        void HandleUpload(HttpRequest&, const std::string&, uint64_t, const uint8_t*, size_t, bool) override;
        void HandleBody(HttpRequest&, const uint8_t*, size_t, uint64_t, uint64_t) override;
        
        bool WantsUpload() const override { return static_cast<bool>(on_upload_); }
        bool WantsBody() const override { return static_cast<bool>(on_body_); }
        uint64_t MaxBody() const override { return max_body_; }

        /// @brief 单独放宽本路由的 body 总量（0 = 用服务器全局值）
        /// @note 配合流式回调使用，用于大文件上传：
        /// 只有路由本身是流式的（有 on_body / on_upload）才不会被前置 413。
        CallbackHandler& SetMaxBody(uint64_t n) { max_body_ = n; return *this; }

        /// @brief 没有主回调 = 平凡处理器（旧接口的 isRequestHandlerTrivial）
        bool IsTrivial() const { return !on_request_; }
        bool HasAnyCallback() const { return on_request_ || on_upload_ || on_body_; }

        /// @brief 获取监听的路由
        const std::string& uri() const { return uri_; }

    private:

        /// @brief 匹配模式（前缀、后缀、精确）
        enum MatchKind : uint8_t {
            kExactOrDir = 0,    // 精确匹配，或 path 以 "uri/" 开头
            kPrefix,            // "/api/*"：前缀匹配
            kSuffix,            // "/*.css"：后缀匹配
        };

        std::string uri_;                       // 绑定的 URL 路径前缀
        uint8_t     method_mask_;               // 监听方法
        uint8_t     match_kind_{kExactOrDir};   // 匹配模式
        std::string match_arg_;                 // kPrefix 的前缀 / kSuffix 的后缀
        RouterFn    on_request_;                // 请求回调
        UploadFn    on_upload_;                 // 上传回调
        BodyFn      on_body_;                   // body 回调
        uint64_t    max_body_{0};               // 0 = 沿用 HttpServer::Limits().max_body
    };

    /// @brief 静态文件处理器
    class StaticHandler : public HttpHandler {
    public:
        StaticHandler(std::string uri, std::string root, std::string cache_control);

        /// @brief 设置默认文件
        StaticHandler& SetDefaultFile(const char* name) { default_file_ = name ? name : ""; return *this; }
        /// @brief 设置缓存控制
        StaticHandler& SetCacheControl(const char* v) { cache_control_ = v ? v : ""; return *this; }
        /// @brief 设置最后修改时间
        StaticHandler& SetLastModified(const char* v) { last_modified_ = v ? v : ""; return *this; }
        /// @brief 设置模板函数
        StaticHandler& SetTemplate(TemplateFn fn) { template_ = std::move(fn); return *this; }

        bool CanHandle(HttpRequest& req) override;
        void HandleRequest(HttpRequest& req) override;

    private:
        bool Resolve(HttpRequest& req, std::string* out_path, bool* out_gzip);

        std::string uri_;                       // 绑定的 URL 路径前缀
        std::string root_;                      // 文件根目录
        std::string default_file_{"index.html"};// 默认文件
        std::string cache_control_;             // 缓存控制
        std::string last_modified_;             // 最后修改时间
        TemplateFn  template_;                  // 模板渲染函数
    };

    /// @brief HTTP 服务端
    /// @note “路由 + 会话分配”：
    ///   AsyncServer（TCP）→ HttpSession（解析/响应）→ HttpHandler（业务）
    class HttpServer {
    public:
        using RouterFn = CallbackHandler::RouterFn;

        explicit HttpServer(uint16_t port);
        ~HttpServer();

        HttpServer(const HttpServer&) = delete;
        HttpServer& operator=(const HttpServer&) = delete;

        /// @brief 切换成 HTTPS；必须在 Begin() 之前调用
        bool EnableTls(size_t tx_capacity = 0, const char* cert_pem = nullptr,
                    const char* key_pem = nullptr);
        bool IsTls() const { return tls_enabled_; }

        void Begin();
        void End();

        // ---------- 路由注册 ----------
        HttpHandler& AddHandler(HttpHandler* handler);   // 接管所有权
        bool RemoveHandler(HttpHandler* handler);

        CallbackHandler& On(const char* uri, RouterFn fn);
        CallbackHandler& On(const char* uri, uint8_t method_mask, RouterFn fn);
        CallbackHandler& On(const char* uri, uint8_t method_mask, RouterFn fn, UploadFn up);
        CallbackHandler& On(const char* uri, uint8_t method_mask, RouterFn fn, UploadFn up, BodyFn body);

        StaticHandler& ServeStatic(const char* uri, const char* root, const char* cache_control = nullptr);

        void OnNotFound(RouterFn fn);
        void OnFileUpload(UploadFn fn);
        void OnRequestBody(BodyFn fn);

        /// @brief 简单重写：from 精确匹配时改成 to（可带 ?a=b）
        void Rewrite(const char* from, const char* to);

        // ---------- 会话内部使用 ----------
        HttpHandler* MatchHandler(HttpRequest& req);
        void ApplyRewrites(HttpRequest& req);
        HttpLimits& Limits() { return limits_; }

        void OnAccept(AsyncConnection* conn);

        /// @brief 重写规则
        struct RewriteRule {
            std::string from;   // 原始路径
            std::string to;     // 重写后的路径
            std::string params; // 参数
            bool match(const std::string& path) const { return from == path; }  // 匹配规则
        };

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;

        AsyncServer server_;                // 服务器
        bool        tls_enabled_{false};    // TLS 是否启用
        bool        begun_{false};          // 是否已经启动
        HttpLimits  limits_{};              // 请求限制
    };

}  // namespace aw

#endif  // AW_HTTP_SERVER_H_
