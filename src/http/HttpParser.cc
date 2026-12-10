#include "aw/HttpParser.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace aw {

    namespace {

        /// @brief 将ASCII标准编码转化为小写
        inline char Lower(char c) {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c;
        }

        /// @brief 在逗号分隔的令牌串里查找子串（Connection: keep-alive, Upgrade）
        bool HasToken(const std::string& value, const char* token) {
            size_t tlen = std::strlen(token);
            size_t pos  = 0;
            while (pos < value.size()) {
                size_t comma = value.find(',', pos);
                if (comma == std::string::npos) comma = value.size();
                size_t b = pos;
                size_t e = comma;
                while (b < e && (value[b] == ' ' || value[b] == '\t')) ++b;
                while (e > b && (value[e - 1] == ' ' || value[e - 1] == '\t')) --e;
                if (e - b == tlen) {
                    bool same = true;
                    for (size_t i = 0; i < tlen; ++i) {
                        if (Lower(value[b + i]) != Lower(token[i])) { same = false; break; }
                    }
                    if (same) return true;
                }
                pos = comma + 1;
            }
            return false;
        }

        /// @brief 解析十进制长度；空串或含非数字返回 false
        bool ParseSize(const std::string& s, uint64_t* out) {
            if (s.empty()) return false;
            uint64_t v = 0;
            for (char c : s) {
                if (c < '0' || c > '9') return false;
                // 防溢出：超过 1/10 就必然溢出
                if (v > (UINT64_MAX - 9) / 10) return false;
                v = v * 10 + static_cast<uint64_t>(c - '0');
            }
            *out = v;
            return true;
        }

        /// @brief 解析十六进制
        int HexDigit(char c) {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        }

    }  // namespace

    // ============================================================
    // 窗口 / carry
    // ------------------------------------------------------------
    // 解析器不持有报文数据。两区：借用区 win_（Feed 传进来的那段）+ 自有区
    // carry_（只装跨段半行 / 回调结束时没读完的残余），各自带游标。
    // ============================================================

    /// @brief 初始化解析器
    /// @param dir 方向（请求、响应）
    /// @param limits 限制
    void HttpParser::Init(Direction dir, const HttpLimits& limits) 
    {
    dir_       = dir;
    limits_    = limits;
    carry_.clear();
    carry_pos_ = 0;
    win_       = nullptr;
    win_len_   = 0;
    pos_       = 0;
    Reset();
}

    /// @brief 重置解析器
    /// @note 两区的数据不清理（ keep-alive可能已经进入了 ）
    void HttpParser::Reset() 
    {
        msg_.Clear();
        chunk_ptr_       = nullptr;
        chunk_len_       = 0;
        head_done_       = false;
        finished_        = false;
        aggregate_       = true;
        in_start_line_   = true;
        error_           = HttpError::kNone;
        head_bytes_      = 0;
        header_count_    = 0;
        body_state_      = BodyState::kLength;
        crlf_cr_         = false;
        body_remaining_  = 0;
        chunk_left_      = 0;
        chunk_count_     = 0;
        body_limit_      = limits_.max_body;   // 会话层可在 OnHead 后按路由放宽
        
        // carry_ / carry_pos_ / win_ / win_len_ / pos_ 一律不动 —— keep-alive 的
        // 下一个请求的字节可能已经压在两区的任意一个里（管线化 / 提前回包），
        // 清掉就等于静默丢包。
    }

    /// @brief 丢掉自有区里已消费的前缀
    /// @note 防止carry_缓存行一直append膨胀
    void HttpParser::CompactCarry() 
    {
        if (carry_pos_ == 0) return;
        if (carry_pos_ >= carry_.size()) {
            carry_.clear();
        } else {
            carry_.erase(0, carry_pos_);
        }
        carry_pos_ = 0;
    }

    /// @brief 把借用区剩余并入自有区，随后丢弃窗口
    /// @note 只在"回调要返回"或"上一段没按契约处理完"时发生：pbuf / rx_plain_
    ///       在此之后会被回收或复用，不搬就是 UAF。正常收完报文时借用区已空，
    ///       这里只有一次比较，没有 memcpy。
    bool HttpParser::StashWinTail() 
    {
        const size_t wrem = WinRem();
        bool ok = true;
        if (wrem) {
            const size_t cap = limits_.max_head + limits_.rx_window_cap + 1;
            if (CarryRem() + wrem > cap) {
                error_ = HttpError::kBodyTooLarge;
                ok = false;
            } else {
                CompactCarry();
                carry_.append(reinterpret_cast<const char*>(win_ + pos_), wrem);
            }
        }
        win_     = nullptr;
        win_len_ = 0;
        pos_     = 0;
        return ok;
    }

    /// @brief 将未解析的字节全部保留下来
    /// @note 用于归还pbuf等引用资源
    void HttpParser::KeepLeftover() 
    {
        StashWinTail();
    }

    /// @brief 从两区里取一段
    /// @param limit 最大取多少
    /// @param n 实际取了多少
    bool HttpParser::TakeRegion(uint64_t limit, const uint8_t** p, size_t* n) 
    {
        size_t rem = CarryRem();
        if (rem) {
            const size_t k = (limit < static_cast<uint64_t>(rem)) ? static_cast<size_t>(limit) : rem;
            if (!k) return false;
            *p = reinterpret_cast<const uint8_t*>(carry_.data()) + carry_pos_;
            *n = k;
            carry_pos_ += k;
            return true;
        }
        rem = WinRem();
        if (!rem) return false;
        const size_t k = (limit < static_cast<uint64_t>(rem)) ? static_cast<size_t>(limit) : rem;
        if (!k) return false;
        *p = win_ + pos_;
        *n = k;
        pos_ += k;
        return true;
    }

    /// @brief 看一眼下一个字节（自有区优先）
    bool HttpParser::PeekByte(uint8_t* c) const 
    {
        if (CarryRem()) { *c = static_cast<uint8_t>(carry_[carry_pos_]); return true; }
        if (WinRem())  {  *c = win_[pos_];                               return true; }
        return false;
    }

    /// @brief 消费 n 字节（调用方保证两区合计 ≥ n）
    void HttpParser::Consume(size_t n) 
    {
        const size_t crem = CarryRem();
        if (crem >= n) {
            carry_pos_ += n;
            return;
        }
        carry_pos_ = carry_.size();
        pos_ += n - crem;
    }

    /// @brief 将未解析的字节交出去（WebSocket 升级）
    std::string HttpParser::TakeRemaining() 
    {
        const size_t crem = CarryRem();
        const size_t wrem = WinRem();
        std::string out;
        if (crem && wrem) {
            out.reserve(crem + wrem);
            out.append(carry_.data() + carry_pos_, crem);
            out.append(reinterpret_cast<const char*>(win_ + pos_), wrem);
        } else if (crem) {
            out.assign(carry_.data() + carry_pos_, crem);
        } else if (wrem) {
            out.assign(reinterpret_cast<const char*>(win_ + pos_), wrem);
        }
        carry_.clear();
        carry_pos_ = 0;
        win_       = nullptr;
        win_len_   = 0;
        pos_       = 0;
        Reset();
        return out;
    }

    // ============================================================
    // 入口
    // ============================================================

    /// @brief 将数据喂给解析器解析
    HttpParser::Result HttpParser::Feed(const uint8_t* data, size_t len) 
    {
        if (error_ != HttpError::kNone) return Result::kError;

        // 继续消化当前两区
        if (!data || !len) return Step();

        // 上一段没按契约处理完
        if (WinRem() && !StashWinTail()) return Result::kError;

        // nocopy，借用区指向喂的数据
        win_     = data;
        win_len_ = len;
        pos_     = 0;
        return Step();
    }

    /// @brief 从自有区缓存中获取一行（不含 CRLF）
    /// @param max_len 行长度上限
    /// @note 取完后推进的是自有区游标 carry_pos_
    ///       只在自有区里找一行，没有行尾返回 kMore 且不动游标
    HttpParser::Line HttpParser::LineInCarry(size_t max_len, HttpError overflow, HttpError bad, const char** line, size_t* len) 
    {
    
        // 1. 无数据
        const size_t rem = CarryRem();
        if (!rem) return Line::kMore;

        // 2. 缺少行尾
        const char* base = carry_.data() + carry_pos_;
        const void* nl   = std::memchr(base, '\n', rem);
        if (!nl) return Line::kMore;

        // 3. 行尾是裸 \n，不是\r\n：语法错误
        const char* e = static_cast<const char*>(nl);
        if (e == base || e[-1] != '\r') {   // 裸 \n：语法错误（顺带避免 e[-1] 越界）
            error_ = bad;
            return Line::kBad;
        }

        // 4. 行长度超限
        const size_t n = static_cast<size_t>(e - base) - 1;
        if (n > max_len) {
            error_ = overflow;
            return Line::kOverflow;
        }

        *line = base;
        *len  = n;
        carry_pos_ += n + 2;                // 更新指针，跳过 CRLF
        return Line::kOk;
    }

    /// @brief 获取一行（不含 CRLF）
    /// @param line 行的起始地址
    /// @param len 行长度
    /// @param max_len 最大行长
    /// @param overflow 溢出时上报的错误 
    /// @param bad 行语法错误时上报的错误
    /// @note 存在行跨界时：将剩余字节 copy 至 carry_
    HttpParser::Line HttpParser::NextLine(const char** line, size_t* len, size_t max_len, HttpError overflow, HttpError bad) 
    {
    
    // 1) 尝试从自有区获取一行
    const Line st = LineInCarry(max_len, overflow, bad, line, len);
    if (st != Line::kMore) return st;

    // 2. 判断自有区（缓存）是否为空
    if (CarryRem()) {
        // 2.1 将缓存补齐到行尾
        const size_t wrem = WinRem();
        if (!wrem) return Line::kMore;
        const char* wp = reinterpret_cast<const char*>(win_ + pos_);
        const void* nl = std::memchr(wp, '\n', wrem);
        const size_t k = nl ? static_cast<size_t>(static_cast<const char*>(nl) - wp) + 1 : wrem;
        if (CarryRem() + k > max_len + 2) {   // 一行最多 max_len + CRLF
            error_ = overflow;
            return Line::kOverflow;
        }
        CompactCarry();
        carry_.append(wp, k);
        pos_ += k;
        return LineInCarry(max_len, overflow, bad, line, len);
    }

    // 3. 自有区空：借用区直接判断
    const size_t wrem = WinRem();
    if (!wrem) return Line::kMore;
    const char* base = reinterpret_cast<const char*>(win_ + pos_);
    const void* nl   = std::memchr(base, '\n', wrem);
    if (!nl) {
        // 3.1 借用区没有行尾
        if (wrem > max_len + 1) {           // 内容 ≥ max_len+1 必然超限
            error_ = overflow;
            return Line::kOverflow;
        }
        CompactCarry();
        carry_.append(base, wrem);
        pos_ = win_len_;
        return Line::kMore;
    }
    const char* e = static_cast<const char*>(nl);
    if (e == base || e[-1] != '\r') {
        error_ = bad;
        return Line::kBad;
    }
    const size_t n = static_cast<size_t>(e - base) - 1;
    if (n > max_len) {
        error_ = overflow;
        return Line::kOverflow;
    }
    *line = base;
    *len  = n;
    pos_ += n + 2;                            // 跳过 CRLF
    return Line::kOk;
}

    // ============================================================
    // 状态机
    // ============================================================

    /// @brief 解析状态机
    HttpParser::Result HttpParser::Step() 
    {
        for (;;) {
            // 头部解析：逐行推进
            if (!head_done_) {
                const char* line = nullptr;
                size_t      n    = 0;
                const Line  st   = NextLine(&line, &n, limits_.max_line, HttpError::kHeaderTooLarge, HttpError::kBadStartLine);
                if (st == Line::kMore) return Result::kNeedMore;
                if (st != Line::kOk) return Result::kError;

                head_bytes_ += n + 2;               // + \r\n
                if (head_bytes_ > limits_.max_head) {
                    error_ = HttpError::kHeaderTooLarge;
                    return Result::kError;
                }

                // 起始行解析
                if (in_start_line_) {
                    if (!ParseStartLine(line, n)) return Result::kError;
                    in_start_line_ = false;
                    continue;
                }

                // 头部解析完成判断：空行
                if (n == 0) {                   
                    PostProcessHead();
                    if (error_ != HttpError::kNone) return Result::kError;

                    head_done_ = true;
                    if (msg_.body_mode == BodyMode::kLength) {
                        body_remaining_ = msg_.content_length;
                        body_state_     = BodyState::kLength;
                    } else if (msg_.body_mode == BodyMode::kChunked) {
                        body_state_ = BodyState::kChunkSize;
                    }
                    return Result::kHeadDone;
                }

                // 头部解析
                if (++header_count_ > limits_.max_headers) {
                    error_ = HttpError::kTooManyHeaders;
                    return Result::kError;
                }
                ParseHeaderLine(line, n);
                continue;
            }

            if (finished_) return Result::kDone;

            // body解析
            switch (msg_.body_mode) 
            {
              case BodyMode::kNone:
                finished_ = true;
                return Result::kDone;

              case BodyMode::kLength: {
                if (body_remaining_ == 0) {
                    finished_ = true;
                    return Result::kDone;
                }
                const uint8_t* p = nullptr;
                size_t         n = 0;
                // @perf 直取两区：不复制、不 erase，游标前移即可
                if (!TakeRegion(body_remaining_, &p, &n)) return Result::kNeedMore;
                chunk_ptr_ = reinterpret_cast<const char*>(p);
                chunk_len_ = n;
                body_remaining_ -= n;
                if (aggregate_) {
                    msg_.AppendBody(p, n, limits_.max_aggregate);
                }
                return Result::kBodyChunk;
            }

              case BodyMode::kChunked:
                switch (body_state_) 
                {
                  case BodyState::kLength:   // 只在 kLength 模式使用，不会到这里
                    break;

                  case BodyState::kChunkSize: {
                    const char* line = nullptr;
                    size_t      n    = 0;
                    const Line  st   = NextLine(&line, &n, limits_.max_chunk_line, HttpError::kBadChunk, HttpError::kBadChunk);
                    if (st == Line::kMore) return Result::kNeedMore;
                    if (st != Line::kOk) return Result::kError;

                    // 十六进制长度，允许 ";ext" 扩展
                    size_t v   = 0;
                    bool   any = false;
                    for (size_t i = 0; i < n; ++i) {
                        char c = line[i];
                        if (c == ';' || c == ' ' || c == '\t') break;
                        int d = HexDigit(c);
                        if (d < 0) {
                            error_ = HttpError::kBadChunk;
                            return Result::kError;
                        }
                        any = true;
                        if (v > (SIZE_MAX >> 4)) {
                            error_ = HttpError::kBadChunk;
                            return Result::kError;
                        }
                        v = (v << 4) | static_cast<size_t>(d);
                    }
                    if (!any) {
                        error_ = HttpError::kBadChunk;
                        return Result::kError;
                    }
                    if (v == 0) {
                        body_state_ = BodyState::kTrailer;
                    } else {
                        if (chunk_count_ + v > body_limit_) {
                            error_ = HttpError::kBodyTooLarge;
                            return Result::kError;
                        }
                        chunk_left_ = v;
                        body_state_ = BodyState::kChunkData;
                    }
                    break;
                }

                  case BodyState::kChunkData: {
                    if (chunk_left_ == 0) {
                        body_state_ = BodyState::kChunkCrlf;
                        break;
                    }
                    const uint8_t* p = nullptr;
                    size_t         n = 0;
                    // @perf 同 kLength：直取两区，游标前移
                    if (!TakeRegion(chunk_left_, &p, &n)) return Result::kNeedMore;
                    chunk_ptr_ = reinterpret_cast<const char*>(p);
                    chunk_len_ = n;
                    chunk_left_  -= n;
                    chunk_count_ += n;
                    if (chunk_left_ == 0) body_state_ = BodyState::kChunkCrlf;
                    if (aggregate_) {
                        msg_.AppendBody(p, n, limits_.max_aggregate);
                    }
                    return Result::kBodyChunk;
                }

                  case BodyState::kChunkCrlf: {
                    uint8_t c = 0;
                    if (!PeekByte(&c)) return Result::kNeedMore;
                    if (crlf_cr_) {
                        // 上一段已确认过 '\r'：这里只等 '\n'，一个字节都不用搬
                        if (c != '\n') {
                            error_ = HttpError::kBadChunk;
                            return Result::kError;
                        }
                        Consume(1);
                        crlf_cr_    = false;
                        body_state_ = BodyState::kChunkSize;
                        break;
                    }
                    if (c != '\r') {
                        error_ = HttpError::kBadChunk;
                        return Result::kError;
                    }
                    Consume(1);
                    crlf_cr_ = true;   // 遇到'\r'，等待 '\n'
                    break;             
                }

                  case BodyState::kTrailer: {
                    const char* line = nullptr;
                    size_t      n    = 0;
                    const Line  st   = NextLine(&line, &n, limits_.max_chunk_line,
                                                HttpError::kBadChunk, HttpError::kBadChunk);
                    if (st == Line::kMore) return Result::kNeedMore;
                    if (st != Line::kOk) return Result::kError;
                    if (n == 0) {
                        finished_ = true;
                        return Result::kDone;
                    }
                    break;   // 忽略 trailer 字段
                  }
                }
                break;
            }
        }
    }

    // ============================================================
    // 头部语义
    // ============================================================

    /// @brief 解析起始行（请求行）
    /// @note 根据请求/响应进行解析请求行
    bool HttpParser::ParseStartLine(const char* line, size_t len) 
    {

        // 请求起始行解析
        if (dir_ == Direction::kRequest) {
            // "METHOD SP target SP HTTP/1.x"：版本一定在尾部
            if (len < 9) return Fail(HttpError::kBadStartLine);
            const char* ver = line + len - 8;
            if (std::memcmp(ver, "HTTP/1.", 7) != 0) return Fail(HttpError::kUnsupportedVersion);

            char minor = ver[7];
            if (minor == '1') {
                msg_.version = Version::kHttp11;
            } else if (minor == '0') {
                msg_.version = Version::kHttp10;
            } else {
                return Fail(HttpError::kUnsupportedVersion);
            }
            if (line[len - 9] != ' ') return Fail(HttpError::kBadStartLine);

            size_t head_len = len - 9;
            size_t sp = 0;
            while (sp < head_len && line[sp] != ' ') ++sp;
            if (sp == 0 || sp >= head_len) return Fail(HttpError::kBadStartLine);

            msg_.is_request = true;
            msg_.method     = ParseMethod(line, sp);
            if (msg_.method == Method::kUnknown) return Fail(HttpError::kBadStartLine);

            size_t tlen = head_len - sp - 1;
            if (tlen == 0 || line[sp + 1] != '/') return Fail(HttpError::kBadStartLine);
            msg_.target.assign(line + sp + 1, tlen);
            msg_.ParseTarget();
            return true;
        }

        // 响应起始行解析
        // "HTTP/1.x SP 3DIGIT [SP reason]"：版本在开头
        if (len < 8 || std::memcmp(line, "HTTP/1.", 7) != 0) {
            return Fail(HttpError::kUnsupportedVersion);
        }
        char minor = line[7];
        if (minor == '1') {
            msg_.version = Version::kHttp11;
        } else if (minor == '0') {
            msg_.version = Version::kHttp10;
        } else {
            return Fail(HttpError::kUnsupportedVersion);
        }
        if (len < 12 || line[8] != ' ') return Fail(HttpError::kBadStartLine);

        const char* p = line + 9;
        if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' ||
            p[2] < '0' || p[2] > '9') {
            return Fail(HttpError::kBadStartLine);
        }
        msg_.is_request = false;
        msg_.status = static_cast<int16_t>((p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0'));
        if (len > 13 && p[3] == ' ') {
            msg_.reason.assign(p + 4, len - 13);
        }
        return true;
    }

    /// @brief 解析请求头的一行
    void HttpParser::ParseHeaderLine(const char* line, size_t len) 
    {
        const char* colon = static_cast<const char*>(std::memchr(line, ':', len));
        if (!colon) return;

        size_t name_len = static_cast<size_t>(colon - line);
        size_t value_start   = name_len + 1;
        while (value_start < len && (line[value_start] == ' ' || line[value_start] == '\t')) value_start ++;

        size_t value_end = len;
        while (value_end > value_start && (line[value_end - 1] == ' ' || line[value_end - 1] == '\t')) --value_end;
        msg_.AddHeader(line, name_len, line + value_start, value_end - value_start);
    }

    /// @brief 处理 HTTP 报文头部
    void HttpParser::PostProcessHead() 
    {
        // 1. 获取6个头字段槽位
        const std::string* conn    = nullptr;   // Connection
        const std::string* te      = nullptr;   // Transfer-Encoding
        const std::string* cl      = nullptr;   // Content-Length
        const std::string* expect  = nullptr;   // Expect
        const std::string* upgrade = nullptr;   // Upgrade
        const std::string* ct      = nullptr;   // Content-Type
        size_t             cl_count = 0;        // Content-Length 出现次数

        const size_t header_count = msg_.HeaderCount();
        for (size_t i = 0; i < header_count; ++i) {
            const Header& h = msg_.HeaderAt(i);
            switch (h.name.size()) 
            {
              case 6:  if (!expect  && IEquals(h.name, "Expect"))            expect  = &h.value; break;
              case 7:  if (!upgrade && IEquals(h.name, "Upgrade"))           upgrade = &h.value; break;
              case 10: if (!conn    && IEquals(h.name, "Connection"))        conn    = &h.value; break;
              case 12: if (!ct      && IEquals(h.name, "Content-Type"))      ct      = &h.value; break;
              case 14:
                if (IEquals(h.name, "Content-Length")) {
                    if (!cl) cl = &h.value;
                    cl_count ++;   // 多个Content-Length检查，检查走私
                }
                break;
              case 17: if (!te      && IEquals(h.name, "Transfer-Encoding")) te      = &h.value; break;
              default: break;
            }
        }

        // 2. 连接复用标记
        msg_.keep_alive = (msg_.version == Version::kHttp11);
        if (conn) {
            if (HasToken(*conn, "close")) msg_.keep_alive = false;
            if (HasToken(*conn, "keep-alive")) msg_.keep_alive = true;
            if (HasToken(*conn, "upgrade")) msg_.keep_alive = true;
        }

        // 3. body 长度解析
        bool chunked = te && HasToken(*te, "chunked");

        if (cl) {
            uint64_t v = 0;
            if (!ParseSize(*cl, &v)) {
                error_ = HttpError::kBadContentLength;
                return;
            }
            // 多个 Content-Length 且值不同 → 按走私攻击拒绝。
            if (cl_count > 1) {
                for (size_t i = 0; i < header_count; i ++) {
                    const Header& h = msg_.HeaderAt(i);
                    if (!IEquals(h.name, "Content-Length")) continue;
                    uint64_t other = 0;
                    if (!ParseSize(h.value, &other) || other != v) {
                        error_ = HttpError::kBadContentLength;
                        return;
                    }
                }
            }
            msg_.content_length = v;
        }

        if (chunked) {
            msg_.body_mode     = BodyMode::kChunked;
            msg_.content_length = 0;
        } else if (msg_.content_length > 0) {
            // 由会话层在 OnHead 里按路由决定（见 HttpHandler::MaxBody）：
            //   - 非流式路由：长度超限就地 413，一个字节都不收（省带宽）
            //   - 流式路由：放行，总量由 body_limit_ 边收边计
            // 解析器只负责语法
            msg_.body_mode = BodyMode::kLength;
        } else {
            msg_.body_mode = BodyMode::kNone;
        }

        // 4. 其它语义头
        if (expect && HasToken(*expect, "100-continue")) msg_.expect_continue = true;
        if (upgrade && IEquals(*upgrade, "websocket")) msg_.upgrade_websocket = true;
        if (ct) msg_.ParseContentType(*ct);
    }

}  // namespace aw
