#include "aw/HttpHandler.h"
#include "aw/HttpRequest.h"

namespace aw {


    /// @brief 检查是否通过过滤器
    bool HttpHandler::Filter(HttpRequest& req) 
    {
        if (!filter_) return true;   // 没设过滤器 = 不过滤
        return filter_(req);
    }

    /// @brief 检查是否通过认证
    bool HttpHandler::CheckAuth(HttpRequest& req) 
    {
        if (!RequiresAuth()) return true;
        return req.Authenticate(username_.c_str(), password_.c_str());
    }

}  // namespace aw
