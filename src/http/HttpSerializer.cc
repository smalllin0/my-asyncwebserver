#include "aw/HttpSerializer.h"

#include <cstdio>
#include <cstring>

namespace aw {

    namespace {

        /// @brief 状态码决定是否允许 Content-Length
        bool AllowsContentLength(int16_t code) 
        {
            if (code == 101 || code == 204 || code == 304) return false;
            if (code >= 100 && code < 200) return false;
            return true;
        }

        /// @brief 添加头部
        void AppendHeader(std::string& out, const char* name, const std::string& value) 
        {
            out += name;
            out += ": ";
            out += value;
            out += "\r\n";
        }

        /// @brief 获取十进制位数
        size_t Digits(size_t v) 
        {
            size_t n = 1;
            while (v >= 10) { v /= 10; ++n; }
            return n;
        }

        /// @brief 响应头的长度
        size_t ResponseHeadLength(const ResponseHead& h) 
        {
            size_t n = 9;                       // "HTTP/1.1 " / "HTTP/1.0 "
            n += 3 + 1;                         // 状态码（恒 3 位）+ 空格
            n += std::strlen(StatusText(h.code));
            n += 2;                             // 状态行 CRLF

            if (AllowsContentLength(h.code)) {
                if (h.chunked) {
                    n += 17 + 2 + 7 + 2;        // Transfer-Encoding: chunked
                } else if (h.send_content_length) {
                    n += 14 + 2 + Digits(h.content_length) + 2;   // Content-Length: <v>
                }
            }
            if (h.content_type && !h.content_type->empty()) {
                n += 12 + 2 + h.content_type->size() + 2;         // Content-Type: <v>
            }
            if (h.code != 101) {
                n += 10 + 2 + 10 + 2;           // Connection: keep-alive（最长分支）
            }
            if (h.headers) {
                for (const auto& hd : *h.headers) {
                    if (hd.name.empty()) continue;
                    n += hd.name.size() + 2 + hd.value.size() + 2;
                }
            }
            if (h.extra_raw) n += h.extra_raw->size();
            n += 2;                             // 头结束的空行
            return n;
        }

    }  // namespace

    /// @brief 返回状态码对应的文本
    const char* StatusText(int16_t code) 
    {
        switch (code) {
            case 100: return "Continue";
            case 101: return "Switching Protocols";
            case 200: return "OK";
            case 201: return "Created";
            case 202: return "Accepted";
            case 204: return "No Content";
            case 206: return "Partial Content";
            case 301: return "Moved Permanently";
            case 302: return "Found";
            case 303: return "See Other";
            case 304: return "Not Modified";
            case 307: return "Temporary Redirect";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 408: return "Request Timeout";
            case 411: return "Length Required";
            case 413: return "Payload Too Large";
            case 414: return "URI Too Long";
            case 415: return "Unsupported Media Type";
            case 416: return "Range Not Satisfiable";
            case 431: return "Request Header Fields Too Large";
            case 500: return "Internal Server Error";
            case 501: return "Not Implemented";
            case 503: return "Service Unavailable";
            case 505: return "HTTP Version Not Supported";
            default:  return "Unknown";
        }
    }

    /// @brief 构建响应头
    std::string BuildResponseHead(const ResponseHead& h) 
    {
        std::string out;
        AppendResponseHead(out, h);
        return out;
    }

    /// @brief 拼接响应头
    void AppendResponseHead(std::string& out, const ResponseHead& h) 
    {
        out.clear();
        out.reserve(ResponseHeadLength(h));

        out += (h.version == Version::kHttp10) ? "HTTP/1.0 " : "HTTP/1.1 ";
        out += std::to_string(static_cast<int>(h.code));
        out.push_back(' ');
        out += StatusText(h.code);
        out += "\r\n";

        bool allow_len = AllowsContentLength(h.code);
        if (h.chunked && allow_len) {
            AppendHeader(out, "Transfer-Encoding", "chunked");
        } else if (h.send_content_length && allow_len) {
            AppendHeader(out, "Content-Length", std::to_string(h.content_length));
        }

        if (h.content_type && !h.content_type->empty()) {
            AppendHeader(out, "Content-Type", *h.content_type);
        }

        // 101 的 Connection 语义由升级响应自己给出（值为 Upgrade），
        // 这里再补一条 keep-alive 会出现重复头
        if (h.code != 101) {
            AppendHeader(out, "Connection", h.keep_alive ? "keep-alive" : "close");
        }

        if (h.headers) {
            for (const auto& hd : *h.headers) {
                if (hd.name.empty()) continue;
                AppendHeader(out, hd.name.c_str(), hd.value);
            }
        }

        if (h.extra_raw) out += *h.extra_raw;

        out += "\r\n";
    }

    /// @brief 构建请求头
    std::string BuildRequestHead(const HttpMessage& req, bool keep_alive, const std::vector<Header>& extra) 
    {
        std::string out;
        out.reserve(256);
        AppendRequestHead(out, req, keep_alive, extra);
        return out;
    }

    /// @brief 追加请求头
    void AppendRequestHead(std::string& out, const HttpMessage& req, bool keep_alive, const std::vector<Header>& extra) 
    {
        out += MethodName(req.method);
        out.push_back(' ');
        if (!req.target.empty()) {
            out += req.target;
        } else {
            out += req.path.empty() ? "/" : req.path;
            if (!req.query.empty()) {
                out.push_back('?');
                out += req.query;
            }
        }
        out += " HTTP/1.1\r\n";

        const bool chunked = (req.body_mode == BodyMode::kChunked);
        const size_t hn = req.HeaderCount();
        for (size_t i = 0; i < hn; ++i) {
            const Header& h = req.HeaderAt(i);
            if (h.name.empty()) continue;
            if (!keep_alive && IEquals(h.name, "Connection")) continue;
            // chunked 上传不能带 Content-Length；调用方若误设了也在这里挡掉。
            if (chunked && IEquals(h.name, "Content-Length")) continue;
            AppendHeader(out, h.name.c_str(), h.value);
        }
        if (chunked) AppendHeader(out, "Transfer-Encoding", "chunked");
        if (!keep_alive) AppendHeader(out, "Connection", "close");

        for (const auto& h : extra) {
            if (h.name.empty()) continue;
            AppendHeader(out, h.name.c_str(), h.value);
        }

        out += "\r\n";
    }

    /// @brief 添加分片数据
    void AppendChunk(std::string& out, const void* data, size_t len) 
    {
        char head[24];
        // 4 位十六进制足够（单块 <= 4096），大块用 8 位
        if (len <= 0xFFFF) {
            std::snprintf(head, sizeof(head), "%04zx\r\n", len);
            out.append(head, 6);
        } else {
            std::snprintf(head, sizeof(head), "%08zx\r\n", len);
            out.append(head, 10);
        }
        if (len) out.append(static_cast<const char*>(data), len);
        out += "\r\n";
    }

}  // namespace aw
