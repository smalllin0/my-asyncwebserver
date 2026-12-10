#ifndef AW_HTTP_HANDLER_H_
#define AW_HTTP_HANDLER_H_

#include <cstdint>
#include <functional>
#include <string>

namespace aw {

    class HttpRequest;

    /// @brief 上传文件处理回调
    /// @param req 当前请求对象
    /// @param filename 文件名
    /// @param index 文件内已交付的字节偏移（64 位，避免 4 GiB 回绕）
    /// @param data 本次交付数据
    /// @param len 数据长度
    /// @param final 是否是最后一个块
    using UploadFn = std::function<void(HttpRequest& req, const std::string& filename, uint64_t index, const uint8_t* data, size_t len, bool final)>;
    /// @brief body 处理回调
    /// @param req 当前请求对象
    /// @param data 本次交付数据
    /// @param len 数据长度
    /// @param index 已交付的字节偏移（64 位，避免 4 GiB 回绕）
    /// @param total 总数据长度
    using BodyFn   = std::function<void(HttpRequest& req, const uint8_t* data, size_t len, uint64_t index, uint64_t total)>;

    /// @brief "不设总量上限"，配合 HttpHandler::MaxBody 使用
    constexpr uint64_t kBodyUnlimited = UINT64_MAX;

    /// @brief 路由处理器基类
    class HttpHandler {
    public:
        virtual ~HttpHandler() = default;

        /// @brief 设置过滤函数
        HttpHandler& SetFilter(std::function<bool(HttpRequest&)> fn) 
        {
            filter_ = std::move(fn);
            return *this;
        }

        /// @brief 设置认证用户名密码
        HttpHandler& SetAuthentication(const char* user, const char* pass) {
            username_ = user ? user : "";
            password_ = pass ? pass : "";
            return *this;
        }

        bool Filter(HttpRequest& req);

        /// @brief 检查是否启用 Basic Auth 认证
        bool RequiresAuth() const { return !username_.empty() && !password_.empty(); }
        bool CheckAuth(HttpRequest& req);

        virtual bool CanHandle(HttpRequest& req) = 0;
        virtual void HandleRequest(HttpRequest& req) = 0;

        /// @brief 处理上传文件
        virtual void HandleUpload(HttpRequest&, const std::string&, uint64_t, const uint8_t*, size_t, bool) {}

        /// @brief 处理 body
        virtual void HandleBody(HttpRequest&, const uint8_t*, size_t, uint64_t, uint64_t) {}

        /// @brief 是否接受上传
        virtual bool WantsUpload() const { return false; }
        /// @brief 是否接受 body
        virtual bool WantsBody() const { return false; }

        /// @brief 是否以"流式"方式消费 body（边收边处理，不整块攒）
        ///
        /// 决定的是**超限时怎么处理**，不是上限本身：
        ///   - false：读头发现 Content-Length 超限 → 直接 413，一个字节都不收
        ///   - true ：放行，边收边交付，累计到 MaxBody() 才断
        /// 大文件上传（mp3 / 固件 / GB 级）走 true，否则会在读头阶段被判死。
        virtual bool AcceptsStream() const { return WantsBody() || WantsUpload(); }

        /// @brief 本报文允许的 body 总量；0 表示沿用 HttpServer::Limits().max_body
        /// @note 只对 AcceptsStream() 为真的路由有意义，普通路由超限一律前置 413。
        virtual uint64_t MaxBody() const { return 0; }

    protected:
        std::string                         username_;  // 用户名
        std::string                         password_;  // 密码
        std::function<bool(HttpRequest&)>   filter_;    // 过滤器
    };

}  // namespace aw

#endif  // AW_HTTP_HANDLER_H_
