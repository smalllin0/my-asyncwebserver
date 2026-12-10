#include "aw/HttpResponse.h"

#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

#include "aw/HttpRequest.h"
#include "aw/HttpSerializer.h"
#include "ITransport.h"

namespace aw {

    using net::kWriteCopy;
    using net::kWriteMore;

    namespace {

    constexpr size_t kBlock = 2048;

    /// @brief 一块的大小：载荷 + chunked 帧头/帧尾（"xxxx\r\n" 与 "\r\n"）
    constexpr size_t kBlockStride = kBlock + 8;

    /// @brief 判断文件是否存在
    bool FileExists(const char* path) 
    {
        struct stat st{};
        return ::stat(path, &st) == 0;
    }

    /// @brief 计算字符串的哈希值
    uint32_t Hash(const char* s) 
    {
        uint32_t h = 5381;
        while (*s) { h = (h << 5) + h + static_cast<uint8_t>(*s); ++s; }
        return h;
    }

}  // namespace

    // ============================================================
    // HttpResponse
    // ============================================================

    HttpResponse::HttpResponse(int16_t code) : code_(code) 
    {
        for (const auto& h : DefaultHeaders::Instance().All()) headers_.push_back(h);
    }

    HttpResponse::~HttpResponse() = default;

    void HttpResponse::SetContentLength(size_t len) 
    {
        content_length_       = len;
        send_content_length_  = true;
        chunked_              = false;
    }

    void HttpResponse::AddHeader(std::string name, std::string value) 
    {
        if (IEquals(name, "Content-Type")) {
            content_type_ = std::move(value);
            return;
        }
        if (IEquals(name, "Content-Length")) {
            SetContentLength(static_cast<size_t>(std::strtoul(value.c_str(), nullptr, 10)));
            return;
        }
        if (IEquals(name, "Connection")) {
            keep_alive_ = IEquals(value, "keep-alive");
            return;
        }
        headers_.push_back({std::move(name), std::move(value)});
    }

    void HttpResponse::SetHeader(const std::string& name, const std::string& value) 
    {
        RemoveHeader(name.c_str());
        AddHeader(name, value);
    }

    void HttpResponse::RemoveHeader(const char* name) 
    {
        if (IEquals(name, "Content-Type")) { content_type_.clear(); return; }
        if (IEquals(name, "Content-Length")) { send_content_length_ = false; return; }
        for (auto it = headers_.begin(); it != headers_.end(); ++it) {
            if (IEquals(it->name, name)) {
                headers_.erase(it);
                return;
            }
        }
    }

    bool HttpResponse::HasHeader(const char* name) const 
    {
        if (IEquals(name, "Content-Type")) return !content_type_.empty();
        for (const auto& h : headers_) {
            if (IEquals(h.name, name)) return true;
        }
        return false;
    }

    /// @brief 发送接口（Copy 版本）：只入队，不推送
    bool HttpResponse::WriteCopy(const void* data, size_t len, net::AppendDone cb, void* ctx)
    {
        if (!req_ || len == 0) return true;
        return req_->Transport().Append(data, len, kWriteCopy | kWriteMore, cb, ctx);
    }

    /// @brief 发送接口（NoCopy 版本）：源内存须活到底层完成回调
    bool HttpResponse::WriteNoCopy(const void* data, size_t len, net::AppendDone cb, void* ctx)
    {
        if (!req_ || len == 0) return true;
        return req_->Transport().Append(data, len, kWriteMore, cb, ctx);
    }

    /// @brief 开始发送一个响应
    void HttpResponse::Begin(HttpRequest& req) 
    {
        if (started_) return;
        started_ = true;
        req_     = &req;

        const HttpMessage& msg = req.Message();
        const bool no_body = (msg.method == Method::kHead) || code_ == 204 || code_ == 304 ||
                            (code_ >= 100 && code_ < 200);

        // HTTP/1.0 没有 chunked：退化成“发到 EOF 为止”，并且必须关连接
        if (chunked_ && msg.version == Version::kHttp10) {
            chunked_             = false;
            send_content_length_ = false;
            keep_alive_          = false;
        }

        ResponseHead head;
        head.code                = code_;
        head.version             = msg.version;
        head.is_head             = no_body;
        head.keep_alive          = keep_alive_ && msg.keep_alive && code_ != 101;
        head.send_content_length = send_content_length_;
        head.content_length      = content_length_;
        head.chunked             = chunked_ && !no_body;
        head.content_type        = &content_type_;
        head.headers             = &headers_;
        AppendResponseHead(head_, head);

        req.Transport().DrainCallback(&HttpResponse::DrainThunk, this);

        // head_ 是响应对象自己的成员
        head_pending_ = !WriteNoCopy(head_.data(), head_.size());

        if (no_body) {
            // 头就是全部内容：等 drain 到来再收尾，保证 head 已进入发送队列
            done_ = true;
        } else if (!head_pending_) {
            Pump();
        }
        req.Flush();
    }

    /// @brief 池空桥接
    void HttpResponse::DrainThunk(void* ctx) 
    {
        static_cast<HttpResponse*>(ctx)->HandleDrain();
    }

    /// @brief 发送池空回调
    void HttpResponse::HandleDrain() 
    {
        if (head_pending_) {
            // 发送池当时满了：先补头，补不上就继续等下一次 drain
            if (!WriteNoCopy(head_.data(), head_.size())) {
                if (req_) req_->Flush();
                return;
            }
            head_pending_ = false;
            if (!done_) Pump();
            if (req_) req_->Flush();
            return;
        }
        if (!done_) {
            Pump();
            if (req_) req_->Flush();
            return;
        }
        if (finished_) return;
        finished_ = true;

        // 先摘掉 drain，避免收尾过程中的 Close/Create 再次回调到这里
        if (req_) req_->Transport().DrainCallback(nullptr, nullptr);

        auto* r = req_;
        req_ = nullptr;
        if (!r) return;

        if (IsUpgrade()) {
            r->UpgradeDone(this);   // 交出连接，随后 delete this
        } else {
            r->ResponseDone(this);  // 会话据此决定 keep-alive 或关闭
        }
        // 此处 this 已被删除，不得再访问任何成员
    }

    // ============================================================
    // BodyResponse
    // ============================================================

    BodyResponse::~BodyResponse() 
    {
        if (block_) std::free(block_);
    }

    /// @brief 一块的发送结果：整块确认 ⇒ 槽可复用；部分确认 ⇒ 留尾巴重发
    void BodyResponse::BlockDone(void* ctx, size_t sent) 
    {
        auto* s = static_cast<BlockSlot*>(ctx);
        if (!s) return;
        s->busy = false;
        if (sent >= s->len) {
            s->off = s->len = 0;
        } else {
            s->off = sent;
        }
    }

    /// @brief 发送body
    void BodyResponse::Pump() 
    {
        if (done_) return;

        // NoCopy 直写：body 常驻的响应（BasicResponse / StaticResponse）
        size_t direct_len = 0;
        if (!chunked_ && !template_) {
            const uint8_t* direct = StableBody(&direct_len);
            if (direct) {
                while (sent_ < direct_len) {
                    const size_t left = direct_len - sent_;
                    const size_t n    = left < kBlock ? left : kBlock;
                    // 失败（发送池满）时 sent_ 不前进
                    if (!WriteNoCopy(direct + sent_, n)) return;
                    sent_ += n;
                }
                eof_  = true;
                done_ = true;
                return;
            }
        }

        // 双槽 Copy
        if (!block_) {
            block_ = static_cast<uint8_t*>(std::malloc(kBlockSlots * kBlockStride));
            if (!block_) return;
            for (size_t i = 0; i < kBlockSlots; ++i) slots_[i] = BlockSlot{};
        }


        for (;;) {
            // 1. 补尾巴：上一轮没入队、或只被确认了一部分的块，原样重发剩余部分
            bool retried = false;
            for (size_t i = 0; i < kBlockSlots; ++i) {
                BlockSlot& s = slots_[i];
                if (s.busy || s.len == 0 || s.off >= s.len) continue;
                // block_ 会被下一轮 Fill 覆写，必须copy
                if (!WriteCopy(block_ + i * kBlockStride + s.off, s.len - s.off, &BlockDone, &s)) {
                    return;                 // 发送池满：块留在槽里，下次 drain 再补
                }
                s.busy  = true;
                s.off   = s.len;
                retried = true;
            }
            if (retried) continue;

            // 2. 源已取完：所有在途块都确认了才算结束
            if (eof_) {
                for (size_t i = 0; i < kBlockSlots; ++i) {
                    if (slots_[i].len != 0) return;
                }
                done_ = true;
                return;
            }

            // 3. 找一个空槽装下一块
            BlockSlot* s   = nullptr;
            size_t     idx = 0;
            for (size_t i = 0; i < kBlockSlots; ++i) {
                if (!slots_[i].busy && slots_[i].len == 0) {
                    s   = &slots_[i];
                    idx = i;
                    break;
                }
            }
            if (!s) return;                 // 槽都在飞：等 BlockDone + drain

            uint8_t*     dst     = block_ + idx * kBlockStride;
            uint8_t*     payload = dst + (chunked_ ? 6 : 0);
            const size_t cursor  = sent_;   // 本块在源中的起点

            // 4. 取下一块。chunked 时载荷从 +6 开始，帧头原地补
            size_t n = Fill(payload, kBlock, cursor);
            if (n == kFillRetry) return;
            if (n > kBlock) n = kBlock;
            sent_ = cursor + n;             // 源游标立刻前进，避免重复取同一段

            if (n == 0) {
                eof_ = true;
                if (!chunked_) continue;    // 无长度声明：EOF 即结束
                static const char kTerm[] = "0\r\n\r\n";
                std::memcpy(dst, kTerm, 5);
                s->len  = 5;
                s->off  = 0;
                if (!WriteCopy(dst, 5, &BlockDone, s)) return;
                s->busy = true;
                s->off  = 5;
                continue;                   // 回到开头结算，然后 eof → done
            }

            if (template_) {
                std::string in(reinterpret_cast<const char*>(payload), n);
                std::string out = template_(in);
                if (out.size() > kBlock) out.resize(kBlock);
                std::memcpy(payload, out.data(), out.size());
                n = out.size();
                if (n == 0) continue;       // 这段被模板吞掉了，接着取下一块
            }

            if (chunked_) {
                static const char kHex[] = "0123456789abcdef";
                char hex[6];
                hex[0] = kHex[(n >> 12) & 0xF];
                hex[1] = kHex[(n >> 8) & 0xF];
                hex[2] = kHex[(n >> 4) & 0xF];
                hex[3] = kHex[n & 0xF];
                hex[4] = '\r';
                hex[5] = '\n';
                std::memcpy(dst, hex, 6);
                dst[n + 6] = '\r';
                dst[n + 7] = '\n';
                s->len  = n + 8;
                s->off  = 0;
                if (!WriteCopy(dst, s->len, &BlockDone, s)) return;
                s->busy = true;
                s->off  = s->len;
                continue;
            }

            const bool last = send_content_length_ && content_length_ != 0 &&
                            cursor + n >= content_length_;
            s->len  = n;
            s->off  = 0;
            if (!WriteCopy(dst, n, &BlockDone, s)) return;
            s->busy = true;
            s->off  = n;
            if (last) eof_ = true;
        }
    }

    BasicResponse::BasicResponse(int16_t code, std::string content_type, std::string body)
        : BodyResponse(code)
        , body_(std::move(body)) 
    {
        SetContentType(std::move(content_type));
        content_length_ = body_.size();
        send_content_length_ = true;
        if (content_length_ && content_type_.empty()) content_type_ = "text/plain";
    }

    size_t BasicResponse::Fill(uint8_t* buf, size_t cap, size_t off) 
    {
        if (off >= body_.size()) return 0;
        const size_t left = body_.size() - off;
        const size_t n    = left < cap ? left : cap;
        if (n) std::memcpy(buf, body_.data() + off, n);
        return n;
    }

    const uint8_t* BasicResponse::StableBody(size_t* len) const 
    {
        *len = body_.size();
        return reinterpret_cast<const uint8_t*>(body_.data());
    }

    StaticResponse::StaticResponse(int16_t code, const void* data, size_t len)
        : BodyResponse(code)
        , data_(static_cast<const uint8_t*>(data))
        , len_(len) 
    {
        content_length_      = len;
        send_content_length_ = true;
    }

    const uint8_t* StaticResponse::StableBody(size_t* len) const
     {
        *len = len_;
        return data_;
    }

    StreamResponse::StreamResponse(std::string content_type, size_t length, BodyFiller filler)
        : BodyResponse(200)
        , filler_(std::move(filler)) 
    {
        SetContentType(std::move(content_type));
        if (length == 0) {
            chunked_             = true;
            send_content_length_ = false;
        } else {
            content_length_      = length;
            send_content_length_ = true;
        }
    }

    size_t StreamResponse::Fill(uint8_t* buf, size_t cap, size_t off) 
    {
        if (!filler_) return 0;
        if (send_content_length_ && content_length_ && off >= content_length_) return 0;
        return filler_(buf, cap, off);
    }

    FileResponse::FileResponse(std::string path, std::string content_type, bool download)
        : path_(std::move(path)) 
    {
        if (content_type.empty()) {
            DetectContentType(path_);
        } else {
            content_type_ = std::move(content_type);
        }

        // 未压缩文件不存在时退回 .gz
        if (!FileExists(path_.c_str()) && !download) {
            std::string gz = path_ + ".gz";
            if (FileExists(gz.c_str())) {
                path_ = gz;
                AddHeader("Content-Encoding", "gzip");
                if (content_type_.empty()) DetectContentType(path_);
            }
        }

        struct stat st{};
        if (::stat(path_.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            length_ = static_cast<size_t>(st.st_size);
            file_   = std::fopen(path_.c_str(), "rb");
        }
        content_length_      = length_;
        send_content_length_ = true;

        std::string disp = download ? "attachment; filename=\"" : "inline; filename=\"";
        size_t slash = path_.find_last_of('/');
        disp += (slash == std::string::npos) ? path_ : path_.substr(slash + 1);
        disp += "\"";
        AddHeader("Content-Disposition", std::move(disp));
    }

    FileResponse::~FileResponse() 
    {
        if (file_) std::fclose(file_);
    }

    size_t FileResponse::Fill(uint8_t* buf, size_t cap, size_t off) 
    {
        if (!file_) return 0;
        if (off >= length_) return 0;
        const size_t left = length_ - off;
        const size_t n    = left < cap ? left : cap;
        // @note 顺序读：Pump 保证 off 单调递增，所以文件指针不用回退
        return std::fread(buf, 1, n, file_);
    }

    /// @brief 探测内容类型
    void FileResponse::DetectContentType(const std::string& path) 
    {
        size_t dot = path.find_last_of('.');
        if (dot == std::string::npos) { content_type_ = "text/plain"; return; }
        std::string ext = path.substr(dot);

        struct { const char* ext; const char* type; } kTable[] = {
            {".html", "text/html"},      {".htm",  "text/html"},
            {".css",  "text/css"},       {".js",   "application/javascript"},
            {".json", "application/json"},{".ico",  "image/x-icon"},
            {".png",  "image/png"},      {".gif",  "image/gif"},
            {".jpg",  "image/jpeg"},     {".jpeg", "image/jpeg"},
            {".svg",  "image/svg+xml"},  {".woff", "font/woff"},
            {".woff2","font/woff2"},     {".ttf",  "font/ttf"},
            {".xml",  "text/xml"},       {".pdf",  "application/pdf"},
            {".zip",  "application/zip"}, {".gz",  "application/x-gzip"},
        };
        uint32_t h = Hash(ext.c_str());
        for (const auto& e : kTable) {
            if (Hash(e.ext) == h) { content_type_ = e.type; return; }
        }
        content_type_ = "text/plain";
    }

    UpgradeResponse::UpgradeResponse(std::vector<Header> headers) : HttpResponse(101) 
    {
        send_content_length_ = false;
        chunked_             = false;
        keep_alive_          = true;
        for (auto& h : headers) headers_.push_back(std::move(h));
        AddHeader("Upgrade", "websocket");
        AddHeader("Connection", "Upgrade");
    }

    void UpgradeResponse::Pump() { done_ = true; }

    DefaultHeaders& DefaultHeaders::Instance() 
    {
        static DefaultHeaders instance;
        return instance;
    }

    void DefaultHeaders::Add(std::string name, std::string value) 
    {
        headers_.push_back({std::move(name), std::move(value)});
    }

    void DefaultHeaders::Clear() { headers_.clear(); }

}  // namespace aw
