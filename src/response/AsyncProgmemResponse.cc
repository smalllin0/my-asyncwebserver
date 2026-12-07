// AsyncProgmemResponse.cc
#include "AsyncProgmemResponse.h"
#include "../request/AsyncWebServerRequest.h"

AsyncProgmemResponse::AsyncProgmemResponse(int code, const std::string& contentType,
                                           const void* content, size_t len,
                                           AwsTemplateProcessor /*callback*/)
    : content_(content)
{
    code_ = code;
    contentType_ = contentType;
    contentLength_ = len;
}

void AsyncProgmemResponse::pump()
{
    if (done_) return;
    if (!req_) { done_ = true; return; }

    // 分片推进：TLS 的明文暂存环只有 4KB，SendPool 又是全局 16 个 chunk 的小池，
    // 一次性 append 整个 body（几 KB）必然失败；而且失败不能当成功处理，
    // 否则就是 Content-Length 写着 5746、实际只发出去 33 字节的半截响应。
    constexpr size_t kSlice = 1024;

    while (offset_ < contentLength_) {
        size_t n = contentLength_ - offset_;
        if (n > kSlice) n = kSlice;
        if (!req_->append(static_cast<const uint8_t*>(content_) + offset_, n)) {
            return;   // 池满 / 窗口满：保留 offset_，等下一次 drain 再来
        }
        offset_ += n;
    }
    done_ = true;
}
