#ifndef AW_HTTP_PARSER_H_
#define AW_HTTP_PARSER_H_

#include <string>

#include "aw/HttpMessage.h"

namespace aw {

/// @brief 增量式 HTTP 报文解析器（请求 / 响应共用）
///
/// 用法（会话层就是这么一个循环）：
/// @code
///   auto r = parser.Feed(data, len);
///   for (;;) {
///       bool stop = false;
///       switch (r) {
///       case kHeadDone:  OnHead();      r = parser.Resume(); break;
///       case kBodyChunk: OnBody(...);   r = parser.Resume(); break;
///       case kDone:      OnMessage();   stop = true; break;  // 别在这里 return
///       case kNeedMore:  stop = true; break;
///       case kError:     OnError();     stop = true; break;
///       }
///       if (stop) break;
///   }
///   parser.KeepLeftover();   // Drive() 返回后统一调一次（见下面「缓冲生命周期」）
/// @endcode
///
/// 设计要点：
///   - 只吃字节、只吐事件，不认识 socket、TLS、路由；
///   - **两区模型**：借用区 `win_` 指向 Feed 传进来的那段内存（pbuf 载荷 /
///     TLS 明文缓冲），自有区 `carry_` 只装"跨段的半行"或"回调结束时没读完
///     的残余"。两者可以同时非空，各自带游标；
///   - **最小拷贝**：行被 TCP 段切开时，只把"补满这一行"的字节拷进 `carry_`，
///     同一段里剩下的字节（后续头字段、body）继续在借用区里零拷贝解析 ——
///     也就是重写前那版 onData 的 `tmp_.append(str, i); ... buf = str + i`
///     行为，只是显式化成两区；
///   - 所有上限都在 HttpLimits 里，超限走 kError，内部缓冲不会无限增长。
///
/// ## 缓冲生命周期（调用方必须遵守的契约）
///
/// 解析器不拥有 Feed 传进来的内存，`win_` 一直指向它：
///
///   - 从 `Feed(data,len)` 开始，到本次回调结束（最后一次 `Resume()` 之后）
///     为止，`data` 必须保持有效、内容不变；
///   - **回调返回前必须调一次 `KeepLeftover()`**。它把借用区里还没解析的
///     字节并入 `carry_`，之后解析器就再也不会碰到那段内存。
///     pbuf / TLS 的 rx_plain_ 在回调返回后立刻回收或复用，漏掉这一步会在
///     下一次 Resume 时读到已释放的内存（管线化的第二个请求、提前回包后
///     剩余的 body 都属于这种"没读完就走了"的情况）。
///   - `ChunkData()` 交出的指针同样"到下一次 Feed 之前"有效：调用方必须在
///     `Resume()` 之前用完（HttpSession / HttpClient 都是这么用的）。它可能
///     指向借用区，也可能指向 `carry_`（上一段遗留的负载）。
class HttpParser {
public:
    enum class Result : uint8_t {
        kNeedMore,    // 数据不足，等下一次 Feed
        kHeadDone,    // 报文头解析完成（每个报文一次）
        kBodyChunk,   // 有一块 body，通过 ChunkData/ChunkLen 取
        kDone,        // 整个报文结束（两区里可能已有下一个报文）
        kError,       // 语法错误或超限，看 Error()
    };

    HttpParser() = default;

    void Init(Direction dir, const HttpLimits& limits);

    /// @brief 准备解析下一个报文
    /// @note 只清报文状态与计数器，**保留** carry_ / 窗口与两个游标 ——
    ///       keep-alive 的粘包字节（下一个请求的头）还压在里两区里。
    void Reset();

    /// @brief 喂数据并推进；data 为 nullptr 表示“继续消化当前两区”
    Result Feed(const uint8_t* data, size_t len);

    /// @brief 恢复解析器状态
    Result Resume() { return Feed(nullptr, 0); }

    void KeepLeftover();

    HttpMessage&       Message() { return msg_; }
    const HttpMessage& Message() const { return msg_; }

    /// @perf body 片段直接指向两区之一（借用区或 carry_ 的剩余），不做中转拷贝。
    const uint8_t* ChunkData() const {
        return reinterpret_cast<const uint8_t*>(chunk_ptr_);
    }
    size_t ChunkLen() const { return chunk_len_; }

    HttpError Error() const { return error_; }
    Direction Dir() const { return dir_; }

    /// @brief 是否把 body 聚合进 Message().body（默认 true，上限 max_aggregate）
    /// @note multipart 上传、以及自己用 OnBody 消费 body 的路由应当关闭
    void SetAggregate(bool v) { aggregate_ = v; }

    /// @brief 本报文允许接收的 body 总量
    /// @note 由会话层在 OnHead 后按路由设置：普通路由取 HttpLimits::max_body，
    ///       流式上传路由可以放到 GB 级。Reset() 会恢复成 limits_.max_body。
    ///       解析器只负责"到量就停"，不该自己决定"这个服务端愿意收多大"。
    void SetBodyLimit(uint64_t n) { body_limit_ = n; }

    /// @brief 两区里是否还留着上个报文之后的数据（keep-alive 粘包 / 管线化）
    bool HasBufferedData() const { return Buffered() > 0; }

    /// @brief 交出剩余字节（WebSocket 升级时用：握手后的帧可能已在两区里）
    std::string TakeRemaining();

    /// @brief 剩余字节数（两区没解析的合计）
    size_t Buffered() const { return CarryRem() + WinRem(); }

private:

    /// @brief Body解析状态
    enum class BodyState : uint8_t {
        kLength,        // 按长度解析 Body
        kChunkSize,     // 分片解析，解长度
        kChunkData,     // 分片解析，解数据
        kChunkCrlf,     // 分片解析，CRLF
        kTrailer        // 分片解析，尾部
    };

    /// @brief 取一行的结果（不含 CRLF）
    enum class Line : uint8_t {
        kOk,        // 拿到了完整一行，游标已推过 CRLF
        kMore,      // 行还没到齐，等下一段
        kBad,       // 没有以 CRLF 结尾（含裸 \n）—— 语法错误
        kOverflow,  // 单行超限
    };

    Result Step();
    Line   NextLine(const char** line, size_t* len, size_t max_len, HttpError overflow, HttpError bad);

    /// @brief 只在自有区里找一行；没有行尾返回 kMore 且不动游标
    Line LineInCarry(size_t max_len, HttpError overflow, HttpError bad, const char** line, size_t* len);

    bool ParseStartLine(const char* line, size_t len);
    void ParseHeaderLine(const char* line, size_t len);
    void PostProcessHead();
    bool Fail(HttpError e) { error_ = e; return false; }

    // ---- 两区游标 ----

    size_t CarryRem() const { return carry_.size() - carry_pos_; }
    size_t WinRem() const   { return win_len_ - pos_; }

    /// @brief 丢掉自有区已消费的前缀（防止 append 让 carry_ 随连接寿命增长）
    void CompactCarry();

    /// @brief 把借用区剩余并入自有区，随后丢弃窗口
    /// @return false 表示并入后超过上限（error_ 已置 kBodyTooLarge）
    bool StashWinTail();

    /// @brief 从两区里取一段（自有区优先），limit 是本次最多取多少
    bool TakeRegion(uint64_t limit, const uint8_t** p, size_t* n);

    /// @brief 看一眼下一个字节（自有区优先）
    bool PeekByte(uint8_t* c) const;

    /// @brief 消费 n 字节（调用方保证两区合计 ≥ n）
    void Consume(size_t n);

    // 自有区数据
    std::string carry_;             // 跨行缓存
    size_t      carry_pos_{0};      // carry_ 里已消费的字节数

    // 借用区数据
    const uint8_t* win_{nullptr};   // 本次 Feed 传入的内存
    size_t         win_len_{0};     // win_ 的长度
    size_t         pos_{0};         // win_ 里已消费的字节数

    /// @perf 本次交付的 body 片段：指向 win_ + 偏移，或 carry_ 内部
    const char* chunk_ptr_{nullptr};
    size_t      chunk_len_{0};

    HttpMessage msg_;
    HttpLimits  limits_{};
    Direction   dir_{Direction::kRequest};
    uint64_t    body_limit_{0};             // body 总量上限，由会话层按路由设置

    bool      head_done_{false};            // 头部已解析完
    bool      finished_{false};             // 本报文已结束
    bool      aggregate_{true};             // 是否聚合 body
    bool      in_start_line_{true};         // 是否进入了起始行解析
    bool      crlf_cr_{false};              // chunk 尾：已见到 '\r'，只等 '\n'
    HttpError error_{HttpError::kNone};

    size_t    head_bytes_{0};               // 头部累计字节（含 CRLF），对 max_head
    size_t    header_count_{0};             // 头字段个数，对 max_headers

    BodyState body_state_{BodyState::kLength};
    /// @note 只有"报文总量"必须是 64 位（C3 的 size_t 只有 32 位，GB 级上传会在
    ///       4GB 处溢出）。chunk_left_ 是"当前这一块 chunk 的剩余"，每轮最多被
    ///       一区长度吃掉一角，size_t 就够。
    ///       副作用：单个 chunk 的上限 = SIZE_MAX，由 kChunkSize 里
    ///       `v > SIZE_MAX >> 4` 提前挡下（实践中客户端单块 8KB~1MB）。
    size_t    chunk_left_{0};               // 当前 chunk 还剩多少载荷（≤ SIZE_MAX）
    uint64_t  body_remaining_{0};           // kLength：还剩多少
    uint64_t  chunk_count_{0};              // kChunked：已累计多少载荷
};

}  // namespace aw

#endif  // AW_HTTP_PARSER_H_
