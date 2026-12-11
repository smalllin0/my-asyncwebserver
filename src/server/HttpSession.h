#ifndef AW_HTTP_SESSION_H_
#define AW_HTTP_SESSION_H_

// ============================================================
// HttpSession —— 服务端一次连接的状态
// ------------------------------------------------------------
// 它是唯一“知道方向”的地方：负责把 ITransport 的字节喂给 HttpParser，
// 把头/体分发给 HttpHandler，再把 HttpResponse 挂回 ITransport。
// HTTP 与 HTTPS 的差异在 Attach 时就已消失（transport 不同而已）。
// ============================================================

#include <atomic>
#include <cstdint>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"

#include "aw/HttpMessage.h"
#include "aw/HttpParser.h"
#include "aw/HttpRequest.h"
#include "ITransport.h"
#include "aw/MultipartReader.h"

namespace aw {

    using net::ITransport;

    class HttpServer;
    class HttpResponse;
    class WebSocketServer;
    class HttpHandler;

    class HttpSession final : private IMultipartSink {
    public:
        HttpSession() = default;
        ~HttpSession();

        bool InUse() const { return in_use_; }

        
        bool HasTransport() const { return transport_ != nullptr; }
        bool ResponsePending() const { return req_.ResponseStarted(); }
        bool Upgraded() const { return upgraded_; }

        void Attach(HttpServer* server, ITransport* transport);
        /// @brief 主动关闭并归还池子（会话不再持有 transport）
        void Close();

        // ---- HttpRequest 转发目标 ----
        ITransport& Transport() { return *transport_; }
        void        Flush();
        void        ResponseDone(HttpResponse* resp);
        void        UpgradeDone(HttpResponse* resp);
        void        SetUpgradeTarget(WebSocketServer* ws) { upgrade_target_ = ws; }
        uint32_t    PeerIp() const;
        uint16_t    PeerPort() const;

        // ---- IMultipartSink ----
        void OnPartBegin(const std::string& name, const std::string& filename,
                        const std::string& content_type, bool is_file) override;
        bool OnPartData(const uint8_t* data, size_t len) override;
        void OnPartEnd() override;

    private:
        static void DataThunk(void* ctx, const uint8_t* data, size_t len);
        static void ClosedThunk(void* ctx);

        void HandleData(const uint8_t* data, size_t len);
        void HandleClosed();

        void Drive(HttpParser::Result r);
        bool OnHead();
        void OnBodyChunk(const uint8_t* data, size_t len);
        void OnMessageDone();
        void OnParseError();

        void SendError(int16_t code, const char* text, bool close);
        void ResetForNext();
        void DetachTransport();
        void FinishSession();
        void ReleaseSelf();

        HttpServer*         server_{nullptr};           // session 所属服务器
        ITransport*         transport_{nullptr};        // session 所属传输接口
        HttpParser          parser_;                    // http 解析器
        HttpRequest         req_;                       // 当前请求对象
        HttpHandler*        handler_{nullptr};          // 匹配到的处理器
        MultipartReader     multipart_;                 // multipart 解析器
        bool                multipart_active_{false};   // 当前是否 multipart 上传

        bool                in_use_{false};             // 当前 session 是否在用
        bool                early_response_{false};     // 已提前回 400/401/404/413 等，后续字节丢弃
        bool                message_done_{false};       // 本报文已上层处理完（防止 kDone 重复触发）
        uint64_t            body_delivered_{0};         // 已交给 HandleBody 的字节数（64 位，GB 级）
        WebSocketServer*    upgrade_target_{nullptr};   // 升级交付的目标 websocket 服务器
        bool                upgraded_{false};           // 是否已升级为 WebSocket

        // multipart 表单字段聚合
        bool          part_is_file_{false};     // 当前 part 是文件还是普通字段
        std::string   part_filename_;           // 文件名
        std::string   part_name_;               // 普通字段名
        std::string   part_value_;              // 普通字段的字段值
        uint64_t      part_size_{0};            // 当前 part 已交付字节数
    };

    /// @brief 弹性会话池（池数据只在 MyBackground 线程访问）
    /// @note 对象按需 nothrow 创建，上限 kCapacity，不会预占 12 个 HttpSession 的 .bss。
    ///       归还时只标记空闲、不打时间戳；由一次性空闲定时器负责收缩：
    ///       连续 kIdleShrinkSec 秒没有任何 Acquire/Release（整池静默），
    ///       定时器到期 → 投递后台任务 → 回收"最冷"的空闲槽，直到只剩 kMinIdle 个。
    ///       归还路径已先 DetachTransport 摘掉 transport 的三个回调，
    ///       此刻 delete 不会有指向该会话的异步引用。
    /// @warning 定时器回调跑在 Timer 守护任务，绝不直接碰 slots_/used_，只投递任务。
    class SessionPool {
    public:
        static SessionPool& Instance();

        HttpSession* Acquire();
        void         Release(HttpSession* session);

    private:
        SessionPool();
        ~SessionPool();
        SessionPool(const SessionPool&)            = delete;
        SessionPool& operator=(const SessionPool&) = delete;

        void ArmTimer();                       ///< Acquire/Release 时重置空闲定时器
        void ShrinkIdle();                     ///< 后台线程：回收多余空闲槽
        static void    OnIdleTimer(TimerHandle_t t);  ///< Timer 守护任务：只投递
        static bool    ShrinkTask(void* arg);         ///< 后台任务体
        static void    ShrinkFreed(void* arg);        ///< 任务析构（含被 Clear）时清标

        #ifdef CONFIG_MY_AW_MAX_CONNECTIONS
            static constexpr size_t kCapacity = CONFIG_MY_AW_MAX_CONNECTIONS;
        #else
            static constexpr size_t kCapacity = 16;
        #endif
        /// 收缩后保留的空闲会话数：复用其内部 string/vector 已撑大的容量，省后续 malloc
        static constexpr size_t     kMinIdle       = 2;
        static constexpr uint32_t   kIdleShrinkSec = 30;

        HttpSession* slots_[kCapacity]{};   ///< 已创建的对象；nullptr = 尚未创建
        bool         used_[kCapacity]{};    ///< 是否被占用
        uint64_t     tick_[kCapacity]{};    ///< 最近使用序号，越大越"热"
        uint64_t     tick_seq_{0};          ///< 递增序号
        size_t       created_{0};           ///< 已创建对象数

        TimerHandle_t      idle_timer_{nullptr};      ///< 一次性空闲收缩定时器
        std::atomic<bool>  shrink_scheduled_{false};  ///< 收缩任务已在队列/在跑
    };

}  // namespace aw

#endif  // AW_HTTP_SESSION_H_
