#include "aw/MultipartReader.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>

namespace aw {

    namespace {

        constexpr size_t kNotFound = static_cast<size_t>(-1);

        /// @brief 获取属性值
        /// @note  从 Content-Disposition 里取属性值：name="a"; filename="b"
        std::string AttrValue(std::string_view line, const char* key) 
        {
            std::string needle = std::string(key) + "=";
            size_t pos = line.find(needle);
            if (pos == std::string_view::npos) return {};
            pos += needle.size();
            if (pos < line.size() && line[pos] == '"') {
                size_t end = line.find('"', pos + 1);
                if (end == std::string_view::npos) return {};
                return std::string(line.substr(pos + 1, end - pos - 1));
            }
            size_t end = line.find(';', pos);
            std::string v(line.substr(pos, end == std::string_view::npos ? std::string_view::npos
                                                                        : end - pos));
            while (!v.empty() && (v.back() == ' ' || v.back() == '\r')) v.pop_back();
            return v;
        }

        /// @brief 判断字符串是否以某个前缀开头（大小写不敏感）
        bool StartsWithI(std::string_view s, const char* prefix) 
        {
            size_t n = 0;
            while (prefix[n]) ++n;
            if (s.size() < n) return false;
            for (size_t i = 0; i < n; ++i) {
                char a = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
                char b = static_cast<char>(std::tolower(static_cast<unsigned char>(prefix[i])));
                if (a != b) return false;
            }
            return true;
        }

    }  // namespace

    /// @brief 在 hay[0,n) 里找 needle[0,m)
    size_t MultipartReader::FindSeq(const char* hay, size_t n, const char* needle, size_t m) 
    {
        if (m == 0 || n < m || !hay) return kNotFound;
        const char   first = needle[0];
        const size_t last  = n - m;
        for (size_t i = 0; i <= last;) {
            const void* p = std::memchr(hay + i, first, last - i + 1);
            if (!p) return kNotFound;
            const size_t j = static_cast<size_t>(static_cast<const char*>(p) - hay);
            if (std::memcmp(hay + j, needle, m) == 0) return j;
            i = j + 1;
        }
        return kNotFound;
    }

    /// @brief 初始化解析器
    bool MultipartReader::Init(const std::string& boundary, IMultipartSink* sink, size_t max_header_bytes) 
    {
        if (boundary.empty() || sink == nullptr) return false;
        delimiter_        = "\r\n--" + boundary;
        sink_             = sink;
        max_header_bytes_ = max_header_bytes;
        state_            = State::kPreamble;
        win_              = nullptr;
        win_len_          = 0;
        pos_              = 0;
        probe_.clear();
        block_.clear();
        carry_.assign("\r\n", 2); // 补首段前的 CRLF，让 boundary 统一成 "\r\n--X" 的形式。
        return true;
    }

    /// @brief 给解析器喂数据，并推进解析
    bool MultipartReader::Feed(const uint8_t* data, size_t len) 
    {
        if (state_ == State::kError) return false;
        if (state_ == State::kDone) return true;

        // 窗口只在这一帧内有效：Step 返回前所有未消费字节都会落进 carry_，
        // 所以 Feed 返回后调用方可以立刻回收 data（pbuf 还池 / TLS 复用明文缓冲）。
        win_     = data;
        win_len_ = len;
        pos_     = 0;

        const bool ok = Step();
        Retire();
        return ok;
    }

    bool MultipartReader::Finish() {
        if (state_ == State::kDone) return true;
        if (state_ == State::kError) return false;
        if (state_ == State::kBody) {
            // 正常应以 boundary 收尾；没有则把剩下的一点点（≤ boundary 长度）交出去
            if (!carry_.empty()) {
                if (!sink_->OnPartData(reinterpret_cast<const uint8_t*>(carry_.data()),
                                    carry_.size())) {
                    return Fail();
                }
                carry_.clear();
            }
            sink_->OnPartEnd();
            state_ = State::kDone;
            return true;
        }
        // 头还没读完就结束：报文不完整
        return Fail();
    }

    /// @brief 扫描 boundary
    /// @param emit 是否触发回调，为false时丢弃载荷
    MultipartReader::Hit MultipartReader::Scan(bool emit) 
    {
        const size_t dlen = delimiter_.size();
        if (!dlen) return Fail(), Hit::kFailed;
        const size_t want = dlen - 1;          // 跨段 boundary 最多需要这么长的尾巴

        // 1. "跨段 boundary"
        if (!carry_.empty()) {
            const size_t avail = win_len_ - pos_;
            const size_t take  = std::min(avail, want);
            probe_.assign(carry_);
            if (take) probe_.append(reinterpret_cast<const char*>(win_) + pos_, take);

            const size_t p = FindSeq(probe_.data(), probe_.size(), delimiter_.data(), dlen);
            if (p != kNotFound && p < carry_.size()) {
                // 命中，且 boundary 起点落在 carry_ 里 ⇒ 载荷 [0,p) 也在 carry_ 里
                if (emit && p && !sink_->OnPartData(reinterpret_cast<const uint8_t*>(carry_.data()), p)) 
                {
                    Fail();
                    return  Hit::kFailed;
                }
                const size_t carry_len = carry_.size();
                const size_t end       = p + dlen;                  // 探针坐标下的 boundary 终点
                pos_ += (end > carry_len) ? (end - carry_len) : 0;  // 吃掉多少窗口字节
                carry_.clear();
                state_ = State::kAfterDelimiter;
                return Hit::kFound;
            }

            if (avail >= want) {
                // 窗口字节足够判定：carry_ 里起不了 boundary，整段都是载荷
                if (emit && !carry_.empty() &&
                    !sink_->OnPartData(reinterpret_cast<const uint8_t*>(carry_.data()), carry_.size())) {
                    return Fail(), Hit::kFailed;
                }
                carry_.clear();
            } else {
                // 窗口太短、还判断不了：只保留"carry_ + 窗口"的最后 want 字节。
                // 整体 ≤ 2*boundary，拷一次可忽略（且只在 <70 字节的碎段上走）。
                probe_.assign(carry_);
                probe_.append(reinterpret_cast<const char*>(win_) + pos_, avail);
                const size_t keep   = std::min(probe_.size(), want);
                const size_t emit_n = probe_.size() - keep;
                if (emit && emit_n && !sink_->OnPartData(reinterpret_cast<const uint8_t*>(probe_.data()), emit_n)) 
                {
                    return Fail(), Hit::kFailed;
                }
                carry_.assign(probe_.data() + emit_n, keep);
                pos_ = win_len_;
                return Hit::kNeedMore;
            }
        }

        // 2. 窗口直接扫
        const char*  base  = reinterpret_cast<const char*>(win_) + pos_;
        const size_t avail = win_len_ - pos_;

        const size_t q = FindSeq(base, avail, delimiter_.data(), dlen);
        if (q != kNotFound) {
            if (emit && q && !sink_->OnPartData(reinterpret_cast<const uint8_t*>(base), q)) {
                return Fail(), Hit::kFailed;
            }
            pos_ += q + dlen;
            state_ = State::kAfterDelimiter;
            return Hit::kFound;
        }

        // 没找到完整 boundary：把"可能是 boundary 前缀"的尾巴留下，其余交出去
        const size_t keep   = std::min(avail, want);
        const size_t emit_n = avail - keep;
        if (emit && emit_n &&
            !sink_->OnPartData(reinterpret_cast<const uint8_t*>(base), emit_n)) {
            return Fail(), Hit::kFailed;
        }
        if (keep) carry_.assign(base + emit_n, keep);
        pos_ = win_len_;
        return Hit::kNeedMore;
    }

    // ============================================================
    // 状态机
    // ============================================================

    /// @brief 解析一步
    /// @return 
    bool MultipartReader::Step() 
    {
        for (;;) {
            switch (state_) 
            {
              case State::kDone: return true;
              case State::kError: return false;
              case State::kPreamble: {
                const Hit h = Scan(/*emit=*/false);     // 前导垃圾直接丢
                if (h == Hit::kFailed) return false;
                if (h == Hit::kNeedMore) return true;
                break;                                  // 命中，state_ 已是 kAfterDelimiter
            }
              case State::kBody: {
                const Hit h = Scan(/*emit=*/true);
                if (h == Hit::kFailed) return false;
                if (h == Hit::kNeedMore) return true;
                sink_->OnPartEnd();
                break;
            }
              case State::kAfterDelimiter: {
                // boundary 之后要么 "--"（整体结束），要么 CRLF（进入段头）
                if (!carry_.empty()) {                 // 跨段：拆成 1+1 判断
                    if (win_len_ == pos_) return true;
                    const char c0 = carry_[0];
                    const char c1 = static_cast<char>(win_[pos_]);
                    if (c0 == '-' && c1 == '-') {
                        carry_.clear();
                        ++pos_;
                        state_ = State::kDone;
                        return true;
                    }
                    if (c0 == '\r' && c1 == '\n') {
                        carry_.clear();
                        ++pos_;
                        block_.clear();
                        state_ = State::kHeaders;
                        break;
                    }
                    return Fail();
                }
                if (win_len_ - pos_ < 2) {
                    if (win_len_ > pos_) {
                        carry_.assign(reinterpret_cast<const char*>(win_) + pos_,  win_len_ - pos_);
                        pos_ = win_len_;
                    }
                    return true;
                }
                const char c0 = static_cast<char>(win_[pos_]);
                const char c1 = static_cast<char>(win_[pos_ + 1]);
                if (c0 == '-' && c1 == '-') {
                    pos_ += 2;
                    state_ = State::kDone;
                    return true;
                }
                if (c0 == '\r' && c1 == '\n') {
                    pos_ += 2;
                    block_.clear();
                    state_ = State::kHeaders;
                    break;
                }
                return Fail();
            }
              case State::kHeaders: {
                    // 段头块必须连续才能解析，所以这里是唯一允许累积的地方。
                    // 它和载荷大小无关（几十到几百字节，max_header_bytes_ 兜底）。
                    if (!carry_.empty()) {
                        block_.append(carry_);
                        carry_.clear();
                    }
                    const size_t avail = win_len_ - pos_;
                    if (!avail) return true;

                    const char* base = reinterpret_cast<const char*>(win_) + pos_;

                    // 1. 跨段：先补最多 3 字节，把 "\r\n\r\n" 补全再看
                    if (!block_.empty()) {
                        const size_t take = std::min(avail, size_t(3));
                        const size_t old  = block_.size();
                        block_.append(base, take);
                        const size_t k = block_.find("\r\n\r\n");
                        if (k != std::string::npos) {
                            const size_t used = (k + 4 > old) ? (k + 4 - old) : 0;
                            pos_ += std::min(used, take);
                            if (k > max_header_bytes_) return Fail();
                            if (!ParsePartHeaders(std::string_view(block_.data(), k))) return false;
                            block_.clear();
                            state_ = State::kBody;
                            sink_->OnPartBegin(part_name_, part_filename_, part_type_,
                                            part_is_file_);
                            break;
                        }
                        // 没命中：回滚这 take 字节（它们还在窗口里），交给下面统一扫
                        block_.resize(old);
                    }

                    // 2. 窗口里直接找段头结束符，载荷留在窗口里不进 block_
                    const size_t k = FindSeq(base, avail, "\r\n\r\n", 4);
                    if (k != kNotFound) {
                        block_.append(base, k);
                        pos_ += k + 4;
                        if (block_.size() > max_header_bytes_) return Fail();
                        if (!ParsePartHeaders(std::string_view(block_.data(), block_.size()))) {
                            return false;
                        }
                        block_.clear();
                        state_ = State::kBody;
                        sink_->OnPartBegin(part_name_, part_filename_, part_type_, part_is_file_);
                        break;
                    }

                    // 3. 整段都是段头文本（没有结束符就不可能已经有载荷）
                    block_.append(base, avail);
                    pos_ = win_len_;
                    if (block_.size() > max_header_bytes_) return Fail();
                    return true;
                }
            }
        }
    }

    /// @brief 解析段头
    /// @note ------WebKitFormBoundary7MA4YWxkTrZu0gW   <-- 第二个分隔符
    ///       Content-Disposition: form-data; name="file1"; filename="a.txt"
    ///       Content-Type: text/plain
    bool MultipartReader::ParsePartHeaders(std::string_view block) {
        part_name_.clear();
        part_filename_.clear();
        part_type_.clear();
        part_is_file_ = false;

        size_t pos = 0;
        while (pos < block.size()) {
            size_t nl = block.find("\r\n", pos);
            if (nl == std::string_view::npos) nl = block.size();
            std::string_view line = block.substr(pos, nl - pos);
            pos = nl + 2;

            if (StartsWithI(line, "Content-Disposition:")) {
                part_name_     = AttrValue(line, "name");
                part_filename_ = AttrValue(line, "filename");
                if (!part_filename_.empty()) part_is_file_ = true;
            } else if (StartsWithI(line, "Content-Type:")) {
                size_t c = line.find(':');
                std::string_view v =
                    (c == std::string_view::npos) ? std::string_view() : line.substr(c + 1);
                while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
                part_type_.assign(v.data(), v.size());
                if (!part_type_.empty()) part_is_file_ = true;
            }
        }
        return true;
    }

}  // namespace aw
