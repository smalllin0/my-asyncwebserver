#ifndef AW_MULTIPART_READER_H_
#define AW_MULTIPART_READER_H_

// ============================================================
// multipart/form-data 流式拆分器
// ------------------------------------------------------------
// 把 body 字节流按 boundary 切成“段”，每段给出头字段
// （name/filename/content-type）和载荷。文件段不缓存内容，
// 直接回调给上层落盘；表单字段由上层自己聚合。
// ============================================================
//
// ## 零拷贝（与 HttpParser 同一套思路）
//
// 窗口式：载荷直接从 Feed 传进来的那段内存交给 sink。
//
// 唯一拷贝是 boundary 的"跨段探测"和"段头块"：
//   - carry_：尾部残留（≤ boundary 长度，典型 20–70 字节）。它在下一段
//     和窗口头部拼成 probe_ 再查 boundary —— 只有这几十字节会被搬，
//     而且是为了解决 "\r\n--bo" | "undary" 这种跨包 boundary。
//   - block_：单个段的头字段块（Content-Disposition 等，典型 100–200 字节），
//     必须连续才能解析；它和载荷大小无关。
// ============================================================

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace aw {

    /// @brief multipart/form-data 数据处理
    class IMultipartSink {
    public:
        virtual ~IMultipartSink() = default;

        /// @brief 找到 \r\n\r\n 且成功解析时回调
        virtual void OnPartBegin(const std::string& name, const std::string& filename, const std::string& content_type, bool is_file) = 0;
        /// @brief 接收到的正文回调
        /// @return false 表示放弃解析
        virtual bool OnPartData(const uint8_t* data, size_t len) = 0;
        
        /// @brief 命中下一个 boundary 或收尾时回调
        virtual void OnPartEnd() = 0;
    };

    /// @brief Multipart 表单拆分器
    /// @note 负责找 boundary、切段、把段头解析成 name/filename/content_type
    class MultipartReader {
    public:
        /// @param boundary Content-Type 里的 boundary（不含前导 "--"）
        bool Init(const std::string& boundary, IMultipartSink* sink, size_t max_header_bytes = 1024);

        /// @brief 喂 body 片段；返回 false 表示协议错误或 sink 中止
        bool Feed(const uint8_t* data, size_t len);

        /// @brief body 传输结束，冲刷尾部残片
        bool Finish();

        bool Done() const { return state_ == State::kDone; }

    private:
        enum class State : uint8_t { 
            kPreamble,          // 第一个 --boundary 之前的前导文本
            kAfterDelimiter,    // 已经消耗 \r\n--boundary\r\n
            kHeaders,           // 段头 Content-Disposition / Content-Type 等 + 空行
            kBody,              // 段载荷本身
            kDone,              // 解析结束
            kError              // 解析错误
        };

        /// @brief 在流里匹配 boundary 的结果
        enum class Hit : uint8_t {
            kNeedMore,   // 数据不够，残留已收进 carry_
            kFound,      // 命中，state_ 已推进到 kAfterDelimiter
            kFailed,     // sink 中止
        };

        /// @brief 找 boundary；@param emit false 丢弃载荷（preamble 阶段）
        Hit Scan(bool emit);

        bool Step();
        bool ParsePartHeaders(std::string_view block);
        bool Fail() { state_ = State::kError; return false; }

        static size_t FindSeq(const char* hay, size_t n, const char* needle, size_t m);
        /// @brief 重置解析窗口
        void Retire() { win_ = nullptr; win_len_ = 0; pos_ = 0; }

        // ---- 窗口（借用 Feed 传入的内存，函数返回前一定 Retire）----
        const uint8_t*  win_{nullptr};              // 数据窗口
        size_t          win_len_{0};                // 窗口大小
        size_t          pos_{0};                    // 解析位置

        std::string     carry_;                     // 跨段而缓存的 boundary
        std::string     probe_;                     // carry_ + 窗口头部，专门查跨段 boundary（复用 capacity）
        std::string     block_;                     // 当前段的头字段块
        std::string     delimiter_;                 // 分隔符 "\r\n--<boundary>"
        IMultipartSink* sink_{nullptr};             // 回调出口
        size_t          max_header_bytes_{1024};    // 最大头部字节数
        State           state_{State::kPreamble};   // 解析状态

        bool            part_is_file_{false};       // 解析到的内容是否是文件
        std::string     part_name_;                 // 解析到的字段名
        std::string     part_filename_;             // 解析到的文件名
        std::string     part_type_;                 // 解析到的内容类型
    };

}  // namespace aw

#endif  // AW_MULTIPART_READER_H_
