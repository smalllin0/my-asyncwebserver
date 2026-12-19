#ifndef AW_URL_H_
#define AW_URL_H_

#include <cstdint>
#include <string>
#include <string_view>

namespace aw {

    /// @brief URL 解析结果（纯字符串，不依赖 lwIP）
    struct Url {
        enum class Scheme : uint8_t {
            kHttp,
            kHttps,
            kWs,
            kWss,
        };

        Scheme      scheme{Scheme::kHttp};
        bool        tls{false};         // https / wss
        std::string host;               // 不含端口；IPv6 字面量不含方括号
        uint16_t    port{80};           // 已填默认端口
        std::string path;               // 以 '/' 开头，含 query，不含 fragment
        std::string host_header;        // Host 头：host 或 host:port（IPv6 带方括号）

        bool IsWebSocket() const {
            return scheme == Scheme::kWs || scheme == Scheme::kWss;
        }
    };

    /// @brief 解析 http/https(/ws/wss) URL
    /// @param allow_websocket true 时接受 ws/wss
    /// @return false = scheme 不认识、host 为空或端口非法
    /// @note 支持 "[::1]:8080" 形式的 IPv6 字面量；fragment(#) 会被截掉。
    bool ParseUrl(std::string_view url, Url& out, bool allow_websocket = false);

}  // namespace aw

#endif  // AW_URL_H_
