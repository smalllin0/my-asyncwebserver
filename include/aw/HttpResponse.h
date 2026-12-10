#ifndef AW_HTTP_RESPONSE_H_
#define AW_HTTP_RESPONSE_H_

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "aw/HttpTypes.h"
#include "ITransport.h"

namespace aw {

    class HttpRequest;

    /// @brief 模板处理：把 "%name%" 换成回调返回的值
    using TemplateFn = std::function<std::string(const std::string&)>;
    /// @brief 流式取数：往 buf 里写最多 cap 字节，返回写入字节数；
    ///        返回 kFillRetry 表示暂时没数据（下一轮 drain 再试）
    using BodyFiller = std::function<size_t(uint8_t* buf, size_t cap, size_t offset)>;

    constexpr size_t kFillRetry = static_cast<size_t>(-1);

    /// @brief 响应基类：只负责“头一次、body 分块”的发送节奏
    class HttpResponse {
    public:
        explicit HttpResponse(int16_t code = 200);
        virtual ~HttpResponse();

        void    SetCode(int16_t code) { code_ = code; }
        int16_t Code() const { return code_; }

        void SetContentType(std::string type) { content_type_ = std::move(type); }
        const std::string& ContentType() const { return content_type_; }

        void SetContentLength(size_t len);
        void AddHeader(std::string name, std::string value);
        void SetHeader(const std::string& name, const std::string& value);
        void RemoveHeader(const char* name);
        bool HasHeader(const char* name) const;

        void SetKeepAlive(bool v) { keep_alive_ = v; }
        bool KeepAlive() const { return keep_alive_; }

        /// @brief 响应自身能界定边界（客户端据此判断"收完了"）
        /// @note 有 Content-Length 或 chunked 终止块 → 客户端会自己关连接，
        ///       服务端就不必主动 FIN（主动关要付 TIME_WAIT，打满 PCB 池）。
        ///       两者都没有（HTTP/1.0 流式）时只能靠 FIN 收尾，必须本端关。
        bool SelfDelimited() const { return send_content_length_ || chunked_; }

        virtual bool Valid() const { return true; }
        virtual bool IsUpgrade() const { return false; }

        /// @brief 发送入口（HttpRequest::Send 调用）
        void Begin(HttpRequest& req);

    protected:
        virtual void Pump() = 0;
        /// @brief 头已全部入队（升级响应在这里交接连接）
        virtual void OnHeadSent() {}

        /// @brief 拷贝写入：Append 返回后源内存即可释放
        /// @note 一律带 kWriteMore，只入队不推送；统一由 Begin / HandleDrain
        ///       在批次末尾调一次 Flush（底层会按队列实际状态重算 MORE）
        bool WriteCopy(const void* data, size_t len,
                       net::AppendDone cb = nullptr, void* ctx = nullptr);

        /// @brief 零拷贝写入：源内存必须活到底层完成回调（TCP=ACK，TLS=明文被消费）
        /// @note 与 WriteCopy 一样只入队，推送同样交给批次末尾的 Flush
        bool WriteNoCopy(const void* data, size_t len,
                         net::AppendDone cb = nullptr, void* ctx = nullptr);

        HttpRequest*        req_{nullptr};              // 关联请求  
        int16_t             code_;                      // 响应状态码
        std::string         content_type_;              // 内容类型
        std::vector<Header> headers_;                   // 响应头部
        size_t              content_length_{0};         // 内容长度
        bool                send_content_length_{true}; // 是否发送内容长度
        bool                chunked_{false};            // 是否分块传输
        bool                keep_alive_{true};          // 是否启用长连接
        bool                head_pending_{false};       // 头发送失败，等 drain 重试
        bool                started_{false};            // 是否已开始发送
        bool                done_{false};               // 响应体已全部 Append 入队（未确认）
        bool                finished_{false};           // 响应已全部发送

    private:
        static void DrainThunk(void* ctx);
        void        HandleDrain();

        std::string head_;      // 响应头部
    };

    /// @brief 带 body 的响应：所有具体类型只实现 Fill()
    class BodyResponse : public HttpResponse {
    public:
        using HttpResponse::HttpResponse;
        ~BodyResponse() override;

        bool Valid() const override { return valid_; }

    protected:
        void Pump() override;
        /// @brief 从源里取下一块
        /// @param off 本块在源中的起始偏移（= 之前各块 Fill 返回长度之和）
        /// @note 实现必须是"顺序读"：Pump 保证按 off 递增调用，不会回头重取。
        virtual size_t Fill(uint8_t* buf, size_t cap, size_t off) = 0;

        /// @brief 整段 body 常驻内存时返回首地址（BasicResponse / StaticResponse 用）
        /// @note 返回非 nullptr 时 Pump 直接从这段内存 nocopy 写出，**不经 block_ 中转**。
        ///       发送层只登记指针：TCP 到 ACK、TLS 到明文被消费才释放借用；响应对象
        ///       正是在那之后的 drain 回调里析构。所以这段内存必须活到响应对象析构，
        ///       期间不得改写或释放。
        virtual const uint8_t* StableBody(size_t* /*len*/) const { return nullptr; }

        void SetChunked(bool v) { chunked_ = v; }
        void SetValid(bool v) { valid_ = v; }
        void SetTemplate(TemplateFn fn) { template_ = std::move(fn); }

        size_t sent_{0};

        /// @brief 同时在途的块数
        /// @note 1 块 → 每块都要等一个 RTT 才发下一块（26KB 页面 = 13 RTT）；
        ///       2 块 → 一个 RTT 里有两块在飞，等价于把窗口翻倍。
        ///       再往上加收益递减，而每块是 2KB 常驻堆（每会话 kBlockSlots × 2KB），
        ///       并发 16 时 3 块就是 96KB，嵌入式 heap 吃不消。
        static constexpr size_t kBlockSlots = 2;

    private:
        /// @brief 一个在途块：buf 里的内容什么时候可以覆写，由它自己说了算
        struct BlockSlot {
            bool          busy{false};  // 等 BlockDone
            size_t        off{0};       // 已入队（或已确认）的字节，尾巴重发从这里起
            size_t        len{0};       // buf 内有效字节数，0 表示空槽
        };

        /// @brief 发送块被对端确认：该槽可以补尾巴或复用
        static void BlockDone(void* ctx, size_t sent);

        bool       valid_{true};            // body 是否有效
        bool       eof_{false};             // 是否结束
        BlockSlot  slots_[kBlockSlots];     // 槽
        uint8_t*   block_{nullptr};         // kBlockSlots 个 (kBlock + 8) 连在一起
        TemplateFn template_;               // 模板处理函数
    };

    /// @brief 固定 body（字符串）响应
    class BasicResponse : public BodyResponse {
    public:
        BasicResponse(int16_t code, std::string content_type, std::string body);

    protected:
        size_t Fill(uint8_t* buf, size_t cap, size_t off) override;
        const uint8_t* StableBody(size_t* len) const override;

    private:
        std::string body_;
    };

    /// @brief 静态响应：直接引用外部资源（flash 内嵌资源、静态表）作为 body
    class StaticResponse : public BodyResponse {
    public:
        StaticResponse(int16_t code, const void* data, size_t len);

        bool Valid() const override { return data_ != nullptr; }

    protected:
        /// @note 永远不会被调用：StableBody 非空时 Pump 走直写路径，不碰 block_
        size_t Fill(uint8_t* /*buf*/, size_t /*cap*/, size_t /*off*/) override {
            return 0;
        }
        const uint8_t* StableBody(size_t* len) const override;

    private:
        const uint8_t* data_{nullptr};
        size_t         len_{0};
    };

    /// @brief 流式 body；length 为 0 表示长度未知（HTTP/1.1 用 chunked）
    class StreamResponse : public BodyResponse {
    public:
        StreamResponse(std::string content_type, size_t length, BodyFiller filler);

        bool Valid() const override { return filler_ != nullptr; }

    protected:
        size_t Fill(uint8_t* buf, size_t cap, size_t off) override;

    private:
        BodyFiller filler_;
    };

    /// @brief 文件响应（自动识别 .gz、自动 Content-Type）
    class FileResponse : public BodyResponse {
    public:
        FileResponse(std::string path, std::string content_type = "", bool download = false);
        ~FileResponse() override;

        bool Valid() const override { return file_ != nullptr; }

    protected:
        size_t Fill(uint8_t* buf, size_t cap, size_t off) override;

    private:
        void DetectContentType(const std::string& path);

        std::string path_;
        FILE*       file_{nullptr};
        size_t      length_{0};
    };

    /// @brief 101 升级响应（无 body）
    class UpgradeResponse : public HttpResponse {
    public:
        explicit UpgradeResponse(std::vector<Header> headers);

        bool IsUpgrade() const override { return true; }

        void* tag{nullptr};

    protected:
        void Pump() override;
    };

    /// @brief 全局默认响应头（CORS、Server 之类），每个响应构造时拷贝一份
    class DefaultHeaders {
    public:
        static DefaultHeaders& Instance();

        void Add(std::string name, std::string value);
        void Clear();
        const std::vector<Header>& All() const { return headers_; }

    private:
        DefaultHeaders() = default;
        std::vector<Header> headers_;
    };

}  // namespace aw

#endif  // AW_HTTP_RESPONSE_H_
