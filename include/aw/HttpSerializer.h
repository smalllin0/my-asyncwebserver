#ifndef AW_HTTP_SERIALIZER_H_
#define AW_HTTP_SERIALIZER_H_

#include <cstdint>
#include <string>
#include <vector>

#include "aw/HttpMessage.h"

namespace aw {

    /// @brief 响应头的组装参数
    struct ResponseHead {
        int16_t              code{200};                 // HTTP 状态码
        Version              version{Version::kHttp11}; // HTTP 版本
        bool                 is_head{false};            // HEAD 请求：头照发，body 不发
        bool                 keep_alive{true};          // 是否保持连接
        bool                 send_content_length{true}; // 是否发送 Content-Length
        bool                 chunked{false};            // 是否分块传输
        size_t               content_length{0};         // 内容长度
        const std::string*   content_type{nullptr};     // 内容类型
        const std::vector<Header>* headers{nullptr};    // 额外头字段
        const std::string*         extra_raw{nullptr};  // 直接拼在头尾的原始行（可选）
    };

    /// @brief 序列化响应头（状态行 + 头字段 + 空行）
    std::string BuildResponseHead(const ResponseHead& h);

    /// @perf 【#3】就地版本：写进调用方给的 string，复用它的 capacity
    ///
    /// 旧：每次 `head_ = BuildResponseHead(head)` —— 返回临时串（一次 malloc），
    ///   移动赋值再把 head_ 原来的 buffer 释放掉，等于每响应一次分配。
    /// 新：直接写进 head_（先 clear 保留 capacity），同一个响应对象第二次起
    ///   零分配。响应对象本身仍由 handler new 出来，所以单次请求还省不掉那次；
    ///   真正归零要等响应对象池化。
    void AppendResponseHead(std::string& out, const ResponseHead& h);

    /// @brief 序列化请求头；target 为空时用 path(+query)
    std::string BuildRequestHead(const HttpMessage& req, bool keep_alive, const std::vector<Header>& extra = {});

    /// @perf 就地版本：写进调用方给的 string，复用它的 capacity
    ///
    /// 客户端 keep-alive 连发时，同一个 HttpClient 复用同一块缓冲 —— 第二条请求
    /// 起请求头部分零分配（BuildRequestHead 每次都要返回一个新串，那一份分配其实
    /// 是纯浪费）。内容与 BuildRequestHead 完全等价。
    void AppendRequestHead(std::string& out, const HttpMessage& req, bool keep_alive, const std::vector<Header>& extra = {});

    /// @brief 追加一个 chunked 分片（含帧头帧尾）
    void AppendChunk(std::string& out, const void* data, size_t len);

    const char* StatusText(int16_t code);

}  // namespace aw

#endif  // AW_HTTP_SERIALIZER_H_
