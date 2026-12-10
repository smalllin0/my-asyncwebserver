#include "aw/HttpMessage.h"

#include <cctype>
#include <cstring>
#include <string_view>

namespace aw {

    namespace {

        const std::string kEmpty;

        /// @brief ASCII 字符转小写；非字母原样返回
        inline char Lower(char c) 
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c;
        }

        /// @brief 获取十六进制值；非法返回 -1
        int HexVal(char c) 
        {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

        /// @brief 字符串相等判断（大小写无关）
        bool EqualsAsciiCi(std::string_view a, const char* b) 
        {
            size_t n = std::strlen(b);
            if (a.size() != n) return false;
            for (size_t i = 0; i < n; ++i) {
                if (Lower(a[i]) != Lower(b[i])) return false;
            }
            return true;
        }

    }  // namespace


    bool IEquals(const std::string& a, const char* b) 
    {
        size_t n = b ? std::strlen(b) : 0;
        if (a.size() != n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (Lower(a[i]) != Lower(b[i])) return false;
        }
        return true;
    }


    bool IEquals(const std::string& a, const std::string& b) 
    {
        return IEquals(a, b.c_str());
    }

    /// @brief 获取方法的名称
    const char* MethodName(Method m) 
    {
        switch (m) {
            case Method::kGet:     return "GET";
            case Method::kPost:    return "POST";
            case Method::kDelete:  return "DELETE";
            case Method::kPut:     return "PUT";
            case Method::kPatch:   return "PATCH";
            case Method::kHead:    return "HEAD";
            case Method::kOptions: return "OPTIONS";
            default:               return "UNKNOWN";
        }
    }

    /// @brief 获取解析方法
    Method ParseMethod(const char* s, size_t len) 
    {
        switch (len) 
        {
          case 3:
            if (s[0] == 'G' && s[1] == 'E' && s[2] == 'T') return Method::kGet;
            if (s[0] == 'P' && s[1] == 'U' && s[2] == 'T') return Method::kPut;
            break;
          case 4:
            if (std::memcmp(s, "POST", 4) == 0) return Method::kPost;
            if (std::memcmp(s, "HEAD", 4) == 0) return Method::kHead;
            break;
          case 5:
            if (std::memcmp(s, "PATCH", 5) == 0) return Method::kPatch;
            break;
          case 6:
            if (std::memcmp(s, "DELETE", 6) == 0) return Method::kDelete;
            break;
          case 7:
            if (std::memcmp(s, "OPTIONS", 7) == 0) return Method::kOptions;
            break;
          default:
            break;
        }
        return Method::kUnknown;
    }

    /// @brief 获取方法对应的值
    uint8_t MethodBit(Method m) 
    {
        switch (m) {
            case Method::kGet:     return kMaskGet;
            case Method::kPost:    return kMaskPost;
            case Method::kDelete:  return kMaskDelete;
            case Method::kPut:     return kMaskPut;
            case Method::kPatch:   return kMaskPatch;
            case Method::kHead:    return kMaskHead;
            case Method::kOptions: return kMaskOptions;
            default:               return 0;
        }
    }

    /// @brief 清除整个Http消息
    void HttpMessage::Clear() {
        is_request          = true;
        method              = Method::kUnknown;
        status              = 0;
        version             = Version::kHttp11;
        header_n_           = 0;
        body_mode           = BodyMode::kNone;
        content_length      = 0;
        keep_alive          = true;
        expect_continue     = false;
        upgrade_websocket   = false;
        is_multipart        = false;
        aggregated          = true;
        target.clear();
        path.clear();
        query.clear();
        reason.clear();
        boundary.clear();
        body.clear();
        params.clear();
    }

    /// @brief 写入一个请求头字段
    void HttpMessage::AddHeader(std::string_view name, std::string_view value)
    {
        if (header_n_ < headers.size()) {
            Header& slot = headers[header_n_];
            slot.name.assign(name);     // 容量够时零分配，这是槽位池的全部意义
            slot.value.assign(value);
        } else {
            headers.push_back(Header{std::string(name), std::string(value)});
        }
        header_n_ ++;
    }

    void HttpMessage::AddHeader(const char* name, size_t name_len, const char* value, size_t value_len) 
    {
        if (header_n_ < headers.size()) {
            Header& slot = headers[header_n_];
            slot.name.assign(name, name_len);
            slot.value.assign(value, value_len);
        } else {
            headers.push_back({std::string(name, name_len), std::string(value, value_len)});
        }
        ++header_n_;
    }

    /// @brief 查找某个请求头的值
    const std::string* HttpMessage::FindHeader(const char* name) const 
    {
        size_t n = std::strlen(name);
        // @perf 【#5】只扫有效槽位 [0, header_n_)；headers.size() 可能更大
        for (size_t i = 0; i < header_n_; ++i) {
            const Header& h = headers[i];
            if (h.name.size() != n) continue;
            bool same = true;
            for (size_t k = 0; k < n; ++k) {
                if (Lower(h.name[k]) != Lower(name[k])) { same = false; break; }
            }
            if (same) return &h.value;
        }
        return nullptr;
    }

    /// @brief 查找某个请求头是否存在
    bool HttpMessage::HasHeader(const char* name) const { return FindHeader(name) != nullptr; }

    /// @brief 获取某个请求头的值
    const std::string& HttpMessage::HeaderValue(const char* name) const 
    {
        const std::string* v = FindHeader(name);
        return v ? *v : kEmpty;
    }

    /// @brief 查找某个参数
    /// @param name 参数名
    /// @param from_form 是否来自表单 
    const Param* HttpMessage::FindParam(const std::string& name, bool from_form) const 
    {
        for (const auto& p : params) {
            if (p.name == name && p.from_form == from_form && !p.is_file) return &p;
        }
        return nullptr;
    }

    /// @brief 查找某个参数
    const Param* HttpMessage::FindParam(const char* name, bool from_form) const 
    {
        size_t n = std::strlen(name);
        for (const auto& p : params) {
            if (p.name.size() == n && p.from_form == from_form && !p.is_file &&
                std::memcmp(p.name.data(), name, n) == 0) {
                return &p;
            }
        }
        return nullptr;
    }

    /// @brief 获取某个参数的值
    const std::string& HttpMessage::Arg(const std::string& name) const 
    {
        const Param* p = FindParam(name, false);
        if (!p) p = FindParam(name, true);
        return p ? p->value : kEmpty;
    }

    /// @brief 获取某个参数的值
    const std::string& HttpMessage::Arg(const char* name) const 
    {
        const Param* p = FindParam(name, false);
        if (!p) p = FindParam(name, true);
        return p ? p->value : kEmpty;
    }

    /// @brief 判断是否有某个参数
    bool HttpMessage::HasArg(const std::string& name) const 
    {
        return FindParam(name, false) != nullptr || FindParam(name, true) != nullptr;
    }

    /// @brief 判断是否有某个参数
    bool HttpMessage::HasArg(const char* name) const 
    {
        return FindParam(name, false) != nullptr || FindParam(name, true) != nullptr;
    }

    /// @brief 把 target 拆成 path/query，并把 query 解析进 params
    /// @note 只由解析器调用；解码失败（%ZZ）按字面量保留，不产生 NUL
    void HttpMessage::ParseTarget() 
    {
        size_t q = target.find('?');
        if (q == std::string::npos) {
            path  = UrlDecode(target);
            query.clear();
            return;
        }
        path  = UrlDecode(target.data(), q);
        query = target.substr(q + 1);

        size_t pos = 0;
        while (pos < query.size()) {
            size_t amp = query.find('&', pos);
            if (amp == std::string::npos) amp = query.size();
            size_t eq = query.find('=', pos);
            if (eq != std::string::npos && eq < amp) {
                Param p;
                p.name  = UrlDecode(query.data() + pos, eq - pos);
                p.value = UrlDecode(query.data() + eq + 1, amp - eq - 1);
                if (!p.name.empty()) params.push_back(std::move(p));
            } else {
                Param p;
                p.name = UrlDecode(query.data() + pos, amp - pos);
                if (!p.name.empty()) params.push_back(std::move(p));
            }
            pos = amp + 1;
        }
    }

    /// @brief 添加查询参数
    void HttpMessage::AddQueryParams(const std::string& q, bool from_form) 
    {
        size_t pos = 0;
        while (pos < q.size()) {
            size_t amp = q.find('&', pos);
            if (amp == std::string::npos) amp = q.size();
            size_t eq = q.find('=', pos);
            Param p;
            p.from_form = from_form;
            if (eq != std::string::npos && eq < amp) {
                p.name  = UrlDecode(q.data() + pos, eq - pos);
                p.value = UrlDecode(q.data() + eq + 1, amp - eq - 1);
            } else {
                p.name = UrlDecode(q.data() + pos, amp - pos);
            }
            if (!p.name.empty()) params.push_back(std::move(p));
            pos = amp + 1;
        }
    }

    /// @brief 由 Content-Type 头推导 boundary / is_multipart
    void HttpMessage::ParseContentType(const std::string& value) 
    {
        size_t semi = value.find(';');
        std::string_view mime(value.data(), semi == std::string::npos ? value.size() : semi);

        // 去掉 mime 尾部空白
        while (!mime.empty() && (mime.back() == ' ' || mime.back() == '\t')) {
            mime.remove_suffix(1);
        }

        if (EqualsAsciiCi(mime, "multipart/form-data")) {
            is_multipart = true;
            size_t b = value.find("boundary=");
            if (b == std::string::npos) return;
            b += 9;
            size_t e = value.find(';', b);
            std::string bv = value.substr(b, e == std::string::npos ? std::string::npos : e - b);
            // 去掉引号与空白
            while (!bv.empty() && (bv.front() == '"' || bv.front() == ' ')) bv.erase(bv.begin());
            while (!bv.empty() && (bv.back() == '"' || bv.back() == ' ' || bv.back() == '\r')) bv.pop_back();
            boundary = std::move(bv);
        }
    }

    /// @brief 追加一块 body；超过 max_aggregate 时停止聚合并置 aggregated=false
    void HttpMessage::AppendBody(const uint8_t* data, size_t len, size_t max_aggregate) 
    {
        if (!aggregated || len == 0) return;
        if (body.size() + len > max_aggregate) {
            // 超限后不再聚合，避免大 body 吃掉堆；已聚合部分保留给调用方判断
            aggregated = false;
            body.clear();
            body.shrink_to_fit();
            return;
        }
        body.append(reinterpret_cast<const char*>(data), len);
    }

    /// @brief Url解码
    std::string UrlDecode(const char* start, size_t len) 
    {
        std::string out;
        out.reserve(len);
        size_t i = 0;
        while (i < len) {
            char c = start[i];
            if (c == '%' && i + 2 < len) {
                int hi = HexVal(start[i + 1]);
                int lo = HexVal(start[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 3;
                    continue;
                }
            }
            if (c == '+') {
                out.push_back(' ');
            } else {
                out.push_back(c);
            }
            ++i;
        }
        return out;
    }

}  // namespace aw
