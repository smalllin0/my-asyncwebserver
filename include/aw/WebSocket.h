#ifndef AW_WEBSOCKET_H_
#define AW_WEBSOCKET_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "aw/HttpHandler.h"
#include "ITransport.h"
#include "aw/WsCodec.h"

namespace aw {

    using net::ITransport;

    class HttpRequest;
    class WebSocketServer;
    class WebSocketConnection;

    /// @brief WebSocket 事件
    enum class WsEvent : uint8_t {
        kOpen,      // 打开 WebSocket 连接
        kClose,     // 关闭 WebSocket 连接
        kText,      // 收齐一条文本消息（UTF-8，不保证校验）
        kBinary,    // 收齐一条二进制消息
        kPong,      // 收到 Pong 消息
        kError,     // 发生错误
    };

    /// @brief 事件回调类型
    using WsEventHandler = std::function<void(WebSocketConnection&, WsEvent,
                                            const uint8_t*, size_t)>;

    /// @brief 一条已升级的连接
    /// @note 生命周期：Attach 时 new，连接关闭时自删并通知 WebSocketServer。
    ///       所有方法都只在 MyBackground 线程上调用。
    class WebSocketConnection {
public:
    void SendText(const std::string& msg);
    void SendBinary(const std::string& msg);
    void Ping(const uint8_t* data = nullptr, size_t len = 0);
    void Close(uint16_t code = 1000, const char* reason = nullptr);

    uint16_t id() const { return id_; }
    bool     IsOpen() const { return open_; }
    uint32_t peerIp() const;
    uint16_t peerPort() const;
    WebSocketServer& server() { return *server_; }

private:
    friend class WebSocketServer;

    WebSocketConnection(ITransport* transport, WebSocketServer* server, uint16_t id);
    ~WebSocketConnection();

    void Start();
    void FeedInitial(std::string initial);
    void Feed(const uint8_t* data, size_t len);


    bool BeginFrame(const WsFrame& head);
    /// @brief 载荷收齐：分发（文本 / 二进制 / 分片末帧）或入队（pong / close）
    void EndFrame();
    /// @brief 把本段字节解掩码写进落点缓冲的尾部（跨段时掩码相位续上）
    void AppendPayload(const uint8_t* src, size_t n);

    /// @param data 指向内部复用缓冲（payload_buf_ / msg_buf_），仅回调内有效
    void Dispatch(uint8_t opcode, const uint8_t* data, size_t len);
    void Enqueue(uint8_t opcode, std::string payload, bool control);
    void Pump();
    void Fail(WsError err, uint16_t close_code);
    /// @param force 停服时用：不等在飞帧确认，立刻拆（否则 server 析构后
    ///              连接还在等 ACK，回头 Detach 会碰到已销毁的 server）
    void Shutdown(bool force = false);

    static void DataThunk(void* ctx, const uint8_t* data, size_t len);
    static void DrainThunk(void* ctx);
    static void ClosedThunk(void* ctx);
    /// @brief 一帧被传输层整块确认（AppendDone）：归还槽位
    static void FrameDone(void* ctx, size_t sent);

    struct Outgoing {
        uint8_t     opcode{0};          // 帧类型
        bool        control{false};     // 是否是控制帧
        bool        close_after{false}; // 是否需要关闭连接
        size_t      offset{0};          // 已经发送载荷字节数
        std::string payload;
    };

    /// @brief 发送槽：一块已经编好、可能还在传输层手里的帧
    static constexpr size_t kTxSlots = 3;
    struct TxSlot {
        std::string buf;                // 整帧字节（帧头 + 载荷），容量复用
        std::atomic<bool> busy{false};  // 是否交给底层占用
    };

    /// @brief 找一个空闲发送槽；全在飞时返回 nullptr，Pump 就等 ACK 再续填
    /// @pre 只能在 has_inflight_ == false 时调用（在飞那帧已占住它的槽）
    TxSlot* AcquireSlot(size_t& idx);

    /// @brief 是否还有帧在传输层手里（槽未归还）
    bool AnySlotBusy() const;

    ITransport*         transport_{nullptr};    // 底层传输层
    WebSocketServer*    server_{nullptr};       // 所属服务器
    uint16_t            id_{0};                 // 连接ID
    bool                open_{true};            // 连接是否打开

    /// @brief 收包缓冲：只有"帧头"会跨段残留，所以上界是 kWsMaxHeader（14 字节）
    ///
    /// 载荷从不在这里落地：帧头一解出就知道 len / mask，后续每个数据段直接
    /// 解掩码写进 payload_buf_ / msg_buf_。这样跨段的 4KB 帧不必先把整帧拼起来
    /// 再解一遍，in_buf_ 时代的"峰值 = 一整帧"也就不存在了。
    std::string     hdr_buf_;                   // 跨段的帧头残留（≤ kWsMaxHeader）
    std::string     msg_buf_;                   // 分片消息的累积缓冲区
    std::string     payload_buf_;               // 单帧载荷的落点（容量复用）
    size_t          msg_len_{0};                // 分片消息已收字节数（与缓冲是否落地无关，用来卡上限）
    uint8_t         msg_opcode_{0};             // 分片消息原始类型
    bool            in_fragmented_{false};      // 是否处于分片中间态

    // 当前帧的收包状态

    bool            rx_in_payload_{false};      // 是否正在接收载荷
    bool            rx_fin_{false};             // 本帧是否末帧
    bool            rx_masked_{false};          // 本帧是否带掩码
    uint8_t         rx_opcode_{0};              // 本帧类型
    uint8_t         rx_mask_[4]{};              // 本帧掩码键
    size_t          rx_plen_{0};                // 本帧载荷总长
    size_t          rx_filled_{0};              // 已写入字节数（同时是掩码相位）
    std::string*    rx_dst_{nullptr};           // 载荷落点（payload_buf_ / msg_buf_）

    std::deque<Outgoing>    queue_;                 // 发送队列
    bool                    close_sent_{false};     // 关闭帧是否已入队
    bool                    close_pending_{false};  // 关闭帧已发，等槽位全部归还再拆连接
    bool                    has_inflight_{false};   // 有一帧编好了但还没进发送池
    uint8_t                 inflight_slot_{0};      // 该帧占用的槽（has_inflight_ 时有效）
    size_t                  inflight_len_{0};       // 该帧的载荷长度（给 queue_ 记账）
    TxSlot                  tx_slots_[kTxSlots];    // 帧缓冲池，寿命跟着 ACK 走
};

    /// @brief WebSocket 端点（服务端）
    class WebSocketServer : public HttpHandler {
    public:
        explicit WebSocketServer(std::string uri);
        ~WebSocketServer() override;

        WebSocketServer(const WebSocketServer&) = delete;
        WebSocketServer& operator=(const WebSocketServer&) = delete;

        void OnEvent(WsEventHandler fn) { on_event_ = std::move(fn); }
        void SetEnabled(bool v) { enabled_ = v; }

        size_t Count() const;
        WebSocketConnection* Client(uint16_t id);

        void TextAll(const std::string& msg);
        void BinaryAll(const std::string& msg);
        void PingAll();
        void CloseAll(uint16_t code = 1000, const char* reason = nullptr);

        void Broadcast(const std::string& msg) { TextAll(msg); }

        bool CanHandle(HttpRequest& req) override;
        void HandleRequest(HttpRequest& req) override;
        bool WantsBody() const override { return false; }

        // ---------- 会话接管 ----------

        void Attach(ITransport* transport, std::string leftover);
        void Detach(WebSocketConnection* conn);

        /// @brief 获取监听的uri
        const std::string& uri() const { return uri_; }

    private:
        friend class WebSocketConnection;

        std::string                       uri_;             // 绑定的 URL 路径前缀
        std::vector<WebSocketConnection*> conns_;
        uint16_t                          next_id_{1};
        bool                              enabled_{true};   // 是否启用
        WsEventHandler                    on_event_;
    };

}  // namespace aw

#endif  // AW_WEBSOCKET_H_
