#ifndef AW_HTTP_MESSAGE_H_
#define AW_HTTP_MESSAGE_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "aw/HttpTypes.h"

namespace aw {

    /// @brief HTTP 报文的纯数据表示
    /// @note 请求与响应共用同一个结构：is_request 决定 start line 的解释，
    /// 其余字段（头、body、keep_alive）对两个方向语义完全一致。
    class HttpMessage {
    public:
        void Clear();

        // ---------- 请求行 ----------
        bool                is_request{true};           // 是否为请求报文
        Method              method{Method::kUnknown};   // 请求方法
        std::string         target;                     // 原始请求目标（含 query，未解码）
        std::string         path;                       // 解码并剥离 query 后的请求路径
        std::string         query;                      // 原始 query 串（不含 '?'）
        Version             version{Version::kHttp11};  // 协议版本
        int16_t             status{0};                  // 响应状态码，仅响应时有效（100–599）
        std::string         reason;                     // 响应原因短语，仅响应时有效

        // ---------- 请求头 ----------
        std::vector<Header> headers;    // 头字段槽位池


        void AddHeader(std::string_view name, std::string_view value);
        void AddHeader(const char* name, size_t name_len, const char* value, size_t value_len);
        /// @brief 预留槽位，避免头多的请求在 AddHeader 里扩容
        void ReserveHeaders(size_t n) { headers.reserve(n); }

        // ---------- 头字段派生出的语义 ----------
        BodyMode    body_mode{BodyMode::kNone}; // 请求体模式（长度、分块）
        bool        keep_alive{true};           // 
        bool        expect_continue{false};     // 
        bool        upgrade_websocket{false};   // 
        bool        is_multipart{false};        // 
        std::string boundary;                   // multipart 边界（不含前导 "--"）
        uint64_t    content_length{0};          // 内容长度

        // ---------- 请求体 ----------
        std::string         body;               // 小于 max_aggregate 的 body 会整块聚合在这里
        bool                aggregated{true};   // 请求体聚合标志
        std::vector<Param>  params;             // 请求参数：query + form

        // ---------- 访问器 ----------
        const std::string* FindHeader(const char* name) const;
        bool               HasHeader(const char* name) const;
        const std::string& HeaderValue(const char* name) const;   // 不存在返回空串

        const Param*       FindParam(const std::string& name, bool from_form = false) const;
        const Param*       FindParam(const char* name, bool from_form = false) const;
        const std::string& Arg(const std::string& name) const;    // 不存在返回空串
        const std::string& Arg(const char* name) const;
        bool               HasArg(const std::string& name) const;
        bool               HasArg(const char* name) const;

        void ParseTarget();
        void ParseContentType(const std::string& value);
        void AddQueryParams(const std::string& query_string, bool from_form);
        void AppendBody(const uint8_t* data, size_t len, size_t max_aggregate);

        const std::vector<Param>& Params() const { return params; }
        /// @brief 获取有效头数量
        size_t                    HeaderCount() const { return header_n_; }
        const Header&             HeaderAt(size_t i) const { return headers[i]; }
        const Param&              ParamAt(size_t i) const { return params[i]; }

    private:
        size_t header_n_{0};        // 有效头数量，`headers` 里超出这段的是可复用槽位
    };

    /// @brief 百分号解码 + '+' → 空格；非法转义按原样保留
    std::string UrlDecode(const char* start, size_t len);

    /// @brief 百分号解码 + '+' → 空格；非法转义按原样保留
    inline std::string UrlDecode(const std::string& s) { return UrlDecode(s.data(), s.size()); }

}  // namespace aw

#endif  // AW_HTTP_MESSAGE_H_
