#ifndef AW_HTTP_TYPES_H_
#define AW_HTTP_TYPES_H_

// ============================================================
// L1 公共类型：方法、版本、头、限额、错误码
// ------------------------------------------------------------
// 本文件与 HttpParser / HttpSerializer / WsCodec 一样，只依赖标准库，
// 不 include 任何 esp_* / lwip 头文件 —— 它们要能在宿主机上直接跑单测。
// ============================================================

#include <cstddef>
#include <cstdint>
#include <string>

namespace aw {

    enum class Method : uint8_t {
        kGet, 
        kPost, 
        kDelete, 
        kPut, 
        kPatch, 
        kHead, 
        kOptions, 
        kUnknown,
    };

    /// @brief 路由用的方法位掩码，与旧组件的 HTTP_GET 等保持同一顺序
    enum MethodMask : uint8_t {
        kMaskGet     = 1u << 0,
        kMaskPost    = 1u << 1,
        kMaskDelete  = 1u << 2,
        kMaskPut     = 1u << 3,
        kMaskPatch   = 1u << 4,
        kMaskHead    = 1u << 5,
        kMaskOptions = 1u << 6,
        kMaskAny     = 0x7F,
    };

    /// @brief 旧接口的方法掩码名，取值与新名字完全相同
    constexpr uint8_t HTTP_GET     = kMaskGet;
    constexpr uint8_t HTTP_POST    = kMaskPost;
    constexpr uint8_t HTTP_DELETE  = kMaskDelete;
    constexpr uint8_t HTTP_PUT     = kMaskPut;
    constexpr uint8_t HTTP_PATCH   = kMaskPatch;
    constexpr uint8_t HTTP_HEAD    = kMaskHead;
    constexpr uint8_t HTTP_OPTIONS = kMaskOptions;
    constexpr uint8_t HTTP_ANY     = kMaskAny;

    const char* MethodName(Method m);
    Method      ParseMethod(const char* s, size_t len);
    uint8_t     MethodBit(Method m);

    /// @brief HTTP 版本
    enum class Version : uint8_t { 
        kHttp10 = 0, 
        kHttp11 = 1 
    };

    /// @brief HTTP 解析方向，用于区分请求和响应
    enum class Direction : uint8_t { 
        kRequest, 
        kResponse 
    };

    enum class BodyMode : uint8_t { 
        kNone,              // 无 body
        kLength,            // body 长度已知
        kChunked            // body 长度未知
    };

    /// @brief 解析错误。会话层据此决定回 400 还是 431
    enum class HttpError : uint8_t {
        kNone = 0,
        kBadStartLine,        // 请求行/状态行语法错误
        kBadHeader,           // 头字段语法错误
        kHeaderTooLarge,      // 单行或整体超限
        kTooManyHeaders,      // 头字段数量超限
        kBadContentLength,    // Content-Length 非数字或重复且不一致
        kBodyTooLarge,        // 超过 max_body
        kBadChunk,            // chunked 编码错误
        kUnsupportedVersion,  // 非 HTTP/1.x
    };

    /// @brief 请求头字段名和值
    struct Header {
        std::string name;
        std::string value;
    };

    // Kconfig 里的字节类上限统一按 KB 表述，这里换算成字节。
    // 宿主机单测没有 sdkconfig.h，走 else 分支的同一套默认值（数值与 Kconfig 默认一致）。
    // 注意：这几个 constexpr 是给 HttpLimits 的默认成员用的，也可以被
    //       HttpServer::Limits() 逐项覆盖。
    #ifdef CONFIG_MY_AW_MAX_HEAD_KB
        constexpr size_t kDefaultMaxHead = static_cast<size_t>(CONFIG_MY_AW_MAX_HEAD_KB) * 1024;
    #else
        constexpr size_t kDefaultMaxHead = 4u * 1024;
    #endif

    #ifdef CONFIG_MY_AW_MAX_LINE_KB
        constexpr size_t kDefaultMaxLine = static_cast<size_t>(CONFIG_MY_AW_MAX_LINE_KB) * 1024;
    #else
        constexpr size_t kDefaultMaxLine = 1u * 1024;
    #endif

    #ifdef CONFIG_MY_AW_MAX_HEADERS
        constexpr size_t kDefaultMaxHeaders = CONFIG_MY_AW_MAX_HEADERS;
    #else
        constexpr size_t kDefaultMaxHeaders = 40;
    #endif

    #ifdef CONFIG_MY_AW_MAX_BODY_MB
        constexpr uint64_t kDefaultMaxBody = static_cast<uint64_t>(CONFIG_MY_AW_MAX_BODY_MB) * 1024 * 1024;
    #elif defined(CONFIG_MY_AW_MAX_BODY_KB)   // 旧配置回退：GB 级用 MB 表达更自然
        constexpr uint64_t kDefaultMaxBody = static_cast<uint64_t>(CONFIG_MY_AW_MAX_BODY_KB) * 1024;
    #else
        constexpr uint64_t kDefaultMaxBody = 1ull * 1024 * 1024;
    #endif

    #ifdef CONFIG_MY_AW_MAX_AGGREGATE_BODY_KB
        constexpr size_t kDefaultMaxAggregate = static_cast<size_t>(CONFIG_MY_AW_MAX_AGGREGATE_BODY_KB) * 1024;
    #else
        constexpr size_t kDefaultMaxAggregate = 16u * 1024;
    #endif

    /// @brief 解析器内部"未消费字节"的上界
    ///
    /// 这个值必须**与文件大小无关**：流式消费时 buf_ 里最多压着几个 TCP 段，
    /// 只有 handler 卡住时才会堆积到这里。它取代了旧实现里
    /// `cap = max_head + max_body + 1` 的写法 —— 那种写法在上传上限提到 GB 级
    /// 时会在 32 位 size_t 上溢出，且让"缓冲上界"跟着文件大小一起涨。
    #ifdef CONFIG_MY_AW_RX_WINDOW_KB
        constexpr size_t kDefaultRxWindow = static_cast<size_t>(CONFIG_MY_AW_RX_WINDOW_KB) * 1024;
    #else
        constexpr size_t kDefaultRxWindow = 64u * 1024;
    #endif

    /// @brief 解析限额。默认值可在 Kconfig 里改，构造时也可逐项覆盖
    struct HttpLimits {
        size_t   max_head        = kDefaultMaxHead;         // 单个报文的 head 总量上限
        size_t   max_line        = kDefaultMaxLine;         // 单行长度上限
        size_t   max_headers     = kDefaultMaxHeaders;      // 单个报文的 header 总量上限
        uint64_t max_body        = kDefaultMaxBody;         // 单个报文的 body 总量上限
        size_t   max_aggregate   = kDefaultMaxAggregate;    // 自动聚合进 body() 的上限
        size_t   max_chunk_line  = 64;                      // chunk-size 行
        size_t   rx_window_cap   = kDefaultRxWindow;        // 未消费字节硬上限
    };

    /// @brief 请求参数（query 或 form）
    struct Param {
        std::string name;               // 参数名
        std::string value;              // 参数值  
        bool        from_form{false};   // 来自表单
        bool        is_file{false};     // 是否是文件上传
        size_t      size{0};            // 文件上传时，文件大小
    };

    /// @brief 大小写不敏感的相等比较（头名称、Connection 令牌都用它）
    bool IEquals(const std::string& a, const char* b);
    bool IEquals(const std::string& a, const std::string& b);

}  // namespace aw

// 旧代码兼容
using aw::HTTP_ANY;
using aw::HTTP_DELETE;
using aw::HTTP_GET;
using aw::HTTP_HEAD;
using aw::HTTP_OPTIONS;
using aw::HTTP_PATCH;
using aw::HTTP_POST;
using aw::HTTP_PUT;

#endif  // AW_HTTP_TYPES_H_
