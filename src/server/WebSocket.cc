#include "aw/WebSocket.h"

#include <algorithm>
#include <cstring>

#include "aw/HttpRequest.h"
#include "aw/HttpResponse.h"
#include "esp_log.h"
#include "Handshake.h"

#ifndef CONFIG_MY_AW_WS_QUEUE
#define CONFIG_MY_AW_WS_QUEUE 8
#endif
#ifndef CONFIG_MY_AW_WS_MAX_MESSAGE_KB
#define CONFIG_MY_AW_WS_MAX_MESSAGE_KB 16
#endif
#ifndef CONFIG_MY_AW_WS_FRAME_KB
#define CONFIG_MY_AW_WS_FRAME_KB 4
#endif

#define TAG "AW-WS"

// ============================================================
// L3 会话层：WebSocket 连接（服务端）
// ------------------------------------------------------------
// 一个 WebSocketConnection = 一条已升级的 TCP 连接 + 两个方向：
//
//   收：ITransport::DataCallback → Feed()
//       → WsDecodeHeader（L2，只解 ≤14 字节帧头）
//       → AppendPayload（边到边解掩码写进 payload_buf_/msg_buf_）
//       → EndFrame（分发到业务 on_event_）
//   发：SendText/SendBinary/Ping/Close → queue_（消息队列）
//       → Pump() → WsEncode（L2）→ ITransport::Append（L0）
//
// 线程模型：全部跑在 MyBackground 单线程上。ITransport 的三个回调、业务
// 回调、SendXxx 必须在同一线程调用，否则 queue_ / tx_slots_ 会竞态。
//
// 关闭有三条入口，最终都会释放自己（其中两条经 Shutdown()）：
//   1. 对端 FIN/RST        → ClosedThunk()：摘回调、删 transport、Detach 自删（不经 Shutdown）
//   2. 收到 close 或本端 Close() → close 帧发出后走 Pump 的 close_after 分支 → Shutdown()
//   3. 协议错              → Fail() → Close() 或直接 Shutdown()
// Shutdown() 里会 Detach() → delete this，所以它之后的代码不得再访问成员。
// ============================================================

namespace aw {

    using net::kWriteCopy;
    using net::kWriteMore;

    namespace {

        // 换算成字节
        constexpr size_t kMaxMessage = static_cast<size_t>(CONFIG_MY_AW_WS_MAX_MESSAGE_KB) * 1024;
        constexpr size_t kMaxFrame   = static_cast<size_t>(CONFIG_MY_AW_WS_FRAME_KB) * 1024;
        constexpr size_t kQueueDepth = CONFIG_MY_AW_WS_QUEUE;

        /// @brief 给"整帧落点"预热：容量够就复用，上一条太大就还回去
        /// @note 只有"上一条是大消息、这条很小"时才真的把缓冲还回去：
        ///       16 条连接各留一个 16 KB 的峰值缓冲，就是半个堆。稳态小消息
        ///       仍走复用路径（capacity 够，clear+resize 不分配）。
        void ResetForPayload(std::string& dst, size_t want) {
            if (dst.capacity() > 4096 && dst.capacity() > want * 4) {
                std::string().swap(dst);
            }
            dst.clear();
        }

    }  // namespace

    // ============================================================
    // WebSocketConnection
    // ============================================================

    /// @brief 构造即为"接管"：transport 的所有权转给本对象
    /// @note 所有权在 Shutdown() / ClosedThunk() 里 delete；
    ///       所以调用方（WebSocketServer::Attach）创建后不得再碰这个 transport。
    WebSocketConnection::WebSocketConnection(ITransport* transport, WebSocketServer* server, uint16_t id)
        : transport_(transport)
        , server_(server)
        , id_(id) 
    {}

    WebSocketConnection::~WebSocketConnection() = default;

    /// @brief 挂传输层回调，接管连接
    /// @note 超时置 0：WebSocket 为长连接，空闲是常态。存活判断交给应用层的
    ///       ping/pong，让 5 秒的接收超时生效会把正常连接全杀掉。
    void WebSocketConnection::Start() 
    {
        if (!transport_) return;
        transport_->DataCallback(&WebSocketConnection::DataThunk, this);
        transport_->DrainCallback(&WebSocketConnection::DrainThunk, this);
        transport_->ClosedCallback(&WebSocketConnection::ClosedThunk, this);
        transport_->SetRxTimeout(0);   // 长连接不设空闲超时，靠 ping 维持
    }

    /// @brief 交付握手包里"顺手带过来"的第一帧
    /// @note 客户端的 101 响应和首个数据帧经常在同一个 TCP 段里，HttpSession
    ///       升级时把剩余字节原样转交到这里。必须等 kOpen 回调之后再喂，
    ///       否则业务还没拿到连接指针就已经收到消息。
    void WebSocketConnection::FeedInitial(std::string initial) 
    {
        if (!initial.empty() && open_) {
            Feed(reinterpret_cast<const uint8_t*>(initial.data()), initial.size());
        }
    }


    void WebSocketConnection::DataThunk(void* ctx, const uint8_t* data, size_t len) 
    {
        static_cast<WebSocketConnection*>(ctx)->Feed(data, len);
    }

    void WebSocketConnection::DrainThunk(void* ctx) 
    {
        static_cast<WebSocketConnection*>(ctx)->Pump();
    }

    /// @brief 对端断开（FIN/RST 或底层回收）：清理并销毁自己
    void WebSocketConnection::ClosedThunk(void* ctx) 
    {
        auto* self = static_cast<WebSocketConnection*>(ctx);
        self->open_ = false;
        ITransport* t = self->transport_;
        self->transport_ = nullptr;
        if (t) {
            t->DataCallback(nullptr, nullptr);
            t->DrainCallback(nullptr, nullptr);
            t->ClosedCallback(nullptr, nullptr);
            delete t;
        }
        WebSocketServer* srv = self->server_;
        srv->Detach(self); 
    }

    /// @brief 收到原始字节：解帧头 → 边到边解掩码 → 逐帧分发
    void WebSocketConnection::Feed(const uint8_t* data, size_t len) 
    {
        if (!open_ || !transport_) return;

        const uint8_t* p = data;
        size_t         n = len;

        for (;;) {
            // 1. 凑帧头
            if (!rx_in_payload_) {
                WsFrame        head{};
                size_t         hlen = 0;
                WsError        err  = WsError::kNone;
                WsDecodeStatus st;

                if (hdr_buf_.empty()) {
                    // 帧头就在本段里，直接在入参上解
                    st = WsDecodeHeader(p, n, head, hlen, true, err);
                    if (st == WsDecodeStatus::kNeedMore) {
                        hdr_buf_.assign(reinterpret_cast<const char*>(p), n);   // 整段都是帧头前缀
                        return;
                    }
                    if (st == WsDecodeStatus::kError) {
                        Fail(err, 1002);
                        return;
                    }
                    p += hlen;
                    n -= hlen;
                } else {
                    // 上一段只到了半个帧头：拼够再解。
                    const size_t have = hdr_buf_.size();
                    const size_t room = kWsMaxHeader - have;
                    const size_t take = std::min(n, room);

                    hdr_buf_.append(reinterpret_cast<const char*>(p), take);

                    st = WsDecodeHeader( reinterpret_cast<const uint8_t*>(hdr_buf_.data()),
                                        hdr_buf_.size(),
                                        head, hlen, 
                                        true, 
                                        err);

                    if (st == WsDecodeStatus::kNeedMore) return;
                    hdr_buf_.clear();
                    if (st == WsDecodeStatus::kError) {
                        Fail(err, 1002);
                        return;
                    }
                    // 只消费真正属于本帧帧头的那部分：hlen 之前是上次留下的字节
                    p += hlen - have;
                    n -= hlen - have;
                }

                if (!BeginFrame(head)) return;   // 帧序/长度不合规，已经关了连接
                rx_in_payload_ = true;
            }

            // 2. 载荷
            // 空载荷帧（空文本、空 ping）在这里自然跳过：need=0 → 直接 EndFrame。
            const size_t need = rx_plen_ - rx_filled_;
            const size_t take = std::min(n, need);
            AppendPayload(p, take);
            p += take;
            n -= take;
            rx_filled_ += take;

            if (rx_filled_ < rx_plen_) return;   // 帧没齐，状态留在成员里等下一段

            rx_in_payload_ = false;
            EndFrame();
            if (!open_) {
                // 收到 close 帧（或业务在回调里 Close）：本块剩下的字节没有意义了。
                // 先 Pump 把关闭帧推出去 -> Shutdown→delete this。
                Pump();
                return;
            }
            if (n == 0) return;
        }
    }

    /// @brief 把本段字节解掩码追加到指定的缓冲
    /// @param src 网络字节（masked 时是掩码态）
    /// @note 掩码相位是**帧内载荷偏移**，不是段内偏移：跨段时从 rx_filled_ 续上，
    void WebSocketConnection::AppendPayload(const uint8_t* src, size_t n) 
    {
        if (!n || !rx_dst_) return;

        const size_t old = rx_dst_->size();
        rx_dst_->resize(old + n);
        uint8_t* out = reinterpret_cast<uint8_t*>(rx_dst_->data()) + old;
        if (rx_masked_) {
            for (size_t i = 0; i < n; ++i) {
                out[i] = static_cast<uint8_t>(src[i] ^ rx_mask_[(rx_filled_ + i) & 3]);
            }
        } else {
            std::memcpy(out, src, n);
        }
    }

    /// @brief 帧头齐了：校验帧序、选定载荷落点
    ///
    /// 落点只有三处：
    ///   - 控制帧 → payload_buf_（≤125 字节，close 要读码、ping 要原样回显）
    ///   - 单帧消息 / 分片末帧 → payload_buf_
    ///   - 分片首帧 / 续帧 → msg_buf_（续写，整条消息最终要连续交给业务）
    ///
    /// @return false 表示已判错并关闭，调用方必须立刻返回（this 可能已释放）
    bool WebSocketConnection::BeginFrame(const WsFrame& head) 
    {
        rx_fin_    = head.fin;
        rx_opcode_ = head.opcode;
        rx_masked_ = head.masked;
        rx_plen_   = head.len;
        rx_filled_ = 0;
        std::memcpy(rx_mask_, head.mask, sizeof(rx_mask_));

        if (WsIsControl(rx_opcode_)) {
            // 控制帧
            ResetForPayload(payload_buf_, rx_plen_);
            rx_dst_ = &payload_buf_;
            return true;
        }

        const auto continute_frmame = (rx_opcode_ == static_cast<uint8_t>(WsOpcode::kContinuation));
        if (continute_frmame && !in_fragmented_) {
            Fail(WsError::kProtocol, 1002);      // 没开过分片就来续帧（对端把 fin 搞反了）
            return false;
        }
        if (!continute_frmame && in_fragmented_) {
            Fail(WsError::kProtocol, 1002);      // 上一条分片没完，又来了新首帧
            return false;
        }

        // 长度校验放在这里，而不是等收齐再看：帧头一解出来就能拒掉伪造的超长帧
        const size_t base = continute_frmame ? msg_len_ : 0;
        if (base + rx_plen_ > kMaxMessage) {
            Fail(WsError::kUnknownOpcode, 1009); // 超长消息报错
            return false;
        }
        msg_len_ = base + rx_plen_;

        if (continute_frmame) {
            rx_dst_ = &msg_buf_;                 // 续帧：往累积缓冲尾部续写
            return true;
        }
        if (rx_fin_) {
            ResetForPayload(payload_buf_, rx_plen_);
            rx_dst_ = &payload_buf_;
        } else {
            msg_opcode_    = rx_opcode_;         // 续帧不带类型，这里记下来
            in_fragmented_ = true;
            ResetForPayload(msg_buf_, rx_plen_);
            rx_dst_        = &msg_buf_;
        }
        return true;
    }

    /// @brief 载荷收齐处理：按 opcode 分发
    /// @note 分片规则：一条消息的首帧带真实 opcode 且 fin=0，
    ///       中间的续帧 opcode=0、fin=0，末帧 opcode=0、fin=1。
    void WebSocketConnection::EndFrame() 
    {
        const uint8_t op  = rx_opcode_;
        const bool    fin = rx_fin_;
        std::string*  dst = rx_dst_;
        rx_dst_ = nullptr;

        switch (op) {
            case static_cast<uint8_t>(WsOpcode::kContinuation):
                if (!fin) return;                // 中间帧：已续写进 msg_buf_
                in_fragmented_ = false;
                msg_len_       = 0;
                Dispatch(msg_opcode_, reinterpret_cast<const uint8_t*>(dst->data()), dst->size());
                return;

            case static_cast<uint8_t>(WsOpcode::kText):
            case static_cast<uint8_t>(WsOpcode::kBinary):
                if (!fin) return;                // 首帧未完：等续帧
                msg_len_ = 0;
                Dispatch(op, reinterpret_cast<const uint8_t*>(dst->data()), dst->size());
                return;

            case static_cast<uint8_t>(WsOpcode::kPing): {
                // RFC 要求自动回 pong，并把 ping 的载荷原样带回（用于对端算 RTT）
                std::string echo(*dst);          // ≤125 字节，罕见，复制一次进队列
                Enqueue(static_cast<uint8_t>(WsOpcode::kPong), std::move(echo), true);
                Pump();
                return;
            }

            case static_cast<uint8_t>(WsOpcode::kPong):
                // 心跳应答：只上报业务（可用来测 RTT / 判活），自身不做任何动作
                if (server_->on_event_) {
                    server_->on_event_(*this, WsEvent::kPong, reinterpret_cast<const uint8_t*>(dst->data()), dst->size());
                }
                return;

            case static_cast<uint8_t>(WsOpcode::kClose): {
                // 载荷前 2 字节是关闭码（网络字节序）；不带码视为 1000 normal
                uint16_t code = 1000;
                if (dst->size() >= 2) {
                    code = static_cast<uint16_t>( (static_cast<uint8_t>((*dst)[0]) << 8) | static_cast<uint8_t>((*dst)[1]));
                }
                if (!close_sent_) {
                    // 回一个同样的关闭码完成握手；close_after 让 Pump 发完就 Shutdown
                    uint8_t buf[2] = {static_cast<uint8_t>(code >> 8), static_cast<uint8_t>(code & 0xFF)};
                    Outgoing out{};
                    out.opcode      = static_cast<uint8_t>(WsOpcode::kClose);
                    out.payload.assign(reinterpret_cast<char*>(buf), 2);
                    out.control     = true;
                    out.close_after = true;
                    queue_.push_back(std::move(out));
                    close_sent_ = true;     // 防止双方互发 close 来回 ping-pong
                }
                open_ = false;   // 关闭帧已入队，Feed 会在处理完本块后 Pump
                return;          // 不可穿到 default，否则会被当成协议错误
            }

            default:
                // 0x3~0x7、0xB~0xF 是保留 opcode
                Fail(WsError::kUnknownOpcode, 1002);
                return;
        }
    }

    /// @brief 把一条完整消息（已解掩码、已拼好分片）交给业务
    /// @note 只有 text/binary 会走到这里；on_event_ 为空说明业务没注册回调，
    ///       消息被静默丢弃（连接照常保活）。
    void WebSocketConnection::Dispatch(uint8_t opcode, const uint8_t* data, size_t len) 
    {
        if (!server_->on_event_) return;
        auto ev = opcode == static_cast<uint8_t>(WsOpcode::kText) ? WsEvent::kText
                                                                : WsEvent::kBinary;
        server_->on_event_(*this, ev, data, len);
    }

    /// @brief 消息入队；不在这里发送，由 Pump 统一按帧切
    /// @param control 控制帧（pong/close）不受队列深度限制
    /// @note 满了丢**新来的**，而不是丢最老的：最老的那条可能已经发出去一半
    ///       （offset > 0），丢掉会让对端收到一条被截断的消息 —— 那比丢一条
    ///       新消息糟得多（对端会一直等剩下的续帧）。
    ///       控制帧不设限的原因：pong 回不去 → 对端心跳超时断链；close 排不进去
    ///       → 关闭握手永远完不成。
    void WebSocketConnection::Enqueue(uint8_t opcode, std::string payload, bool control) 
    {
        if (!control && queue_.size() >= kQueueDepth) {
            ESP_LOGW(TAG, "发送队列已满，丢弃一条 %u 字节消息", static_cast<unsigned>(payload.size()));
            return;
        }
        Outgoing out{};
        out.opcode  = opcode;
        out.payload = std::move(payload);
        out.control = control;
        queue_.push_back(std::move(out));
    }

    /// @brief 把 queue_ 里的消息编成帧送进传输层
    void WebSocketConnection::Pump() 
    {
        if (!transport_) return;

        bool appended = false;

        for (;;) {
            // 关闭帧已在池里：等所有在飞帧被 ACK 归还槽位后再拆自己。
            if (close_pending_) {
                transport_->Flush();        // 必须先推出去：Append 只是入队       
                if (has_inflight_ || AnySlotBusy()) return;
                open_ = false;
                Shutdown();             // 内部 delete this，之后不可再访问成员
                return;
            }

            if (has_inflight_) {
                // 发送中的帧
                TxSlot& s = tx_slots_[inflight_slot_];
                if (!transport_->Append(s.buf.data(), s.buf.size(), kWriteMore, &FrameDone, &s)) {
                    if (appended) transport_->Flush();
                    return;
                }

                // 整帧已入队：推进当前消息
                appended = true;
                has_inflight_ = false;
                if (!queue_.empty()) {
                    auto& m = queue_.front();
                    m.offset += inflight_len_;
                    if (m.offset >= m.payload.size()) {
                        bool close_after = m.close_after;
                        queue_.pop_front();
                        if (close_after) {
                            // 关闭帧已在池里：不再接收新数据，等它和其余在飞帧被确认
                            close_pending_ = true;
                            open_          = false;
                        }
                    }
                }
                continue;
            }

            if (queue_.empty()) {
                // 尽量多添加数据再Flush，避免频繁 lwip 调用。
                transport_->Flush();
                return;
            }

            // 切一块载荷并编帧
            Outgoing& m = queue_.front();
            size_t remain = m.payload.size() - m.offset;
            size_t n = remain > kMaxFrame ? kMaxFrame : remain;
            bool fin = (m.offset + n == m.payload.size());
            uint8_t opcode = m.offset == 0 ? m.opcode : 0x00;   // 分片 opcode
            if (m.payload.empty() && m.offset == 0) {
                // 空载荷：仍要发一帧（如空文本、空 ping）
                fin = true;
            }

            size_t idx = 0;
            TxSlot* s = AcquireSlot(idx);
            if (!s) {
                // 槽全在飞：Flush 一下，等它回来
                if (appended) transport_->Flush();
                return;
            }

            s->buf.assign(WsFrameSize(n), '\0');
            size_t written = WsEncode(reinterpret_cast<uint8_t*>(s->buf.data()), s->buf.size(),
                                    fin, opcode, false, nullptr,
                                    reinterpret_cast<const uint8_t*>(m.payload.data()) + m.offset, n);
            if (written == 0) {
                // 只可能是参数非法（长度或 opcode），重试永远不会成功：
                ESP_LOGE(TAG, "编码帧失败（载荷 %u）", static_cast<unsigned>(n));
                s->buf.clear();
                queue_.pop_front();
                continue;
            }
            s->buf.resize(written);
            s->busy.store(true, std::memory_order_release);     // 这块内存归传输层了，直到 FrameDone
            inflight_slot_ = static_cast<uint8_t>(idx);
            inflight_len_  = n;                                 // 载荷长度
            has_inflight_  = true;
        }
    }

    /// @brief 找空闲槽（has_inflight_ 为 false 时调用，在飞那帧已占住自己的槽）
    WebSocketConnection::TxSlot* WebSocketConnection::AcquireSlot(size_t& idx) 
    {
        for (size_t i = 0; i < kTxSlots; ++i) {
            if (!tx_slots_[i].busy.load(std::memory_order_acquire)) {
                idx = i;
                return &tx_slots_[i];
            }
        }
        return nullptr;
    }

    /// @brief 检查是否有空槽
    bool WebSocketConnection::AnySlotBusy() const 
    {
        for (size_t i = 0; i < kTxSlots; ++i) {
            if (tx_slots_[i].busy.load(std::memory_order_acquire)) return true;
        }
        return false;
    }

    /// @brief 一帧被传输层整块确认：归还槽位
    /// @note 回调发生在 SendPool::Ack / Recycle 的锁外（允许再 Append），这里只放槽；
    ///       Sent() 每次确认都会跟一次 drain，Pump 在那里被重新拉起续填。
    void WebSocketConnection::FrameDone(void* ctx, size_t sent) 
    {
        (void)sent;
        auto* s = static_cast<TxSlot*>(ctx);
        if (s) s->busy.store(false, std::memory_order_release);
    }

    /// @brief 发送一条文本消息
    void WebSocketConnection::SendText(const std::string& msg) 
    {
        Enqueue(static_cast<uint8_t>(WsOpcode::kText), msg, false);
        Pump();
    }

    /// @brief 发送一条二进制消息（语义与 SendText 相同，只是 opcode 不同）
    void WebSocketConnection::SendBinary(const std::string& msg) 
    {
        Enqueue(static_cast<uint8_t>(WsOpcode::kBinary), msg, false);
        Pump();
    }

    /// @brief 发心跳；载荷 ≤125 字节（控制帧上限），超出截断
    /// @note 对端会原样回 pong，业务可在 kPong 回调里据此估算 RTT
    void WebSocketConnection::Ping(const uint8_t* data, size_t len) 
    {
        if (len > kWsMaxControlPayload) len = kWsMaxControlPayload;
        std::string payload(reinterpret_cast<const char*>(data), len);
        Enqueue(static_cast<uint8_t>(WsOpcode::kPing), std::move(payload), true);
        Pump();
    }

    /// @brief 本端主动关闭：入队 close 帧，该帧（及其余在飞帧）被确认后 Shutdown
    /// @param code   关闭码（1000 normal 等）
    /// @param reason UTF-8 原因串，最长 123 字节 = 125（控制帧上限）- 2（关闭码）
    void WebSocketConnection::Close(uint16_t code, const char* reason) 
    {
        if (!open_) return;
        std::string payload;
        payload.push_back(static_cast<char>(code >> 8));
        payload.push_back(static_cast<char>(code & 0xFF));
        if (reason) {
            size_t n = std::strlen(reason);
            if (n > 123) n = 123;
            payload.append(reason, n);
        }
        close_sent_ = true;
        Outgoing out{};
        out.opcode      = static_cast<uint8_t>(WsOpcode::kClose);
        out.payload     = std::move(payload);
        out.control     = true;
        out.close_after = true;   // Pump 发完这一帧 Flush → Shutdown
        queue_.push_back(std::move(out));
        Pump();
    }

    /// @brief 协议错误：通知业务，然后尽量"优雅"地关
    /// @param err        L2 给出的具体错误（仅用于日志）
    /// @param close_code 要发给对端的关闭码（1002 协议错 / 1009 消息过大）
    void WebSocketConnection::Fail(WsError err, uint16_t close_code) 
    {
        ESP_LOGW(TAG, "协议错误 %u，关闭 %u", static_cast<int>(err), close_code);
        if (server_->on_event_) {
            server_->on_event_(*this, WsEvent::kError, nullptr, 0);
        }
        if (!close_sent_ && transport_) {
            Close(close_code, nullptr);
            return;   // Close 会在队列空后 Shutdown
        }
        Shutdown();
    }

    /// @brief 关连接并销毁自己
    /// @note 还有帧在传输层手里时不能立刻拆：槽位缓冲是本对象的成员，而
    ///       SendPool 结算 chunk 时会回调 FrameDone 写回槽位（tcp_err 路径上
    ///       这个回调甚至可能来自 tcpip 线程）。所以先把关闭标记立住、丢掉
    ///       待发队列，由 drain 驱动 Pump 在"槽位全部归还"后再进来收尾。
    void WebSocketConnection::Shutdown(bool force) 
    {
        if (!force && transport_ && (has_inflight_ || AnySlotBusy())) {
            close_pending_ = true;
            open_          = false;
            queue_.clear();         // 已经决定关闭，剩余消息不再发
            transport_->Flush();    // 同上：不推出去就等不到 ACK，收尾会卡死
            return;
        }
        if (transport_) {
            auto* t = transport_;
            transport_ = nullptr;
            t->DataCallback(nullptr, nullptr);
            t->DrainCallback(nullptr, nullptr);
            t->ClosedCallback(nullptr, nullptr);
            t->Close();
            delete t;
        }
        open_ = false;
        auto* srv = server_;
        server_ = nullptr;
        srv->Detach(this);  
    }

    // 对端地址：连接可能已经关了（transport_ 为空），此时返回 0 而不是崩
    uint32_t WebSocketConnection::peerIp() const 
    {
        return transport_ ? transport_->PeerIp() : 0;
    }

    uint16_t WebSocketConnection::peerPort() const 
    {
        return transport_ ? transport_->PeerPort() : 0;
    }

    // ==========================================================
    // WebSocketServer
    // =============================================================

    WebSocketServer::WebSocketServer(std::string uri) : uri_(std::move(uri)) {}

    WebSocketServer::~WebSocketServer() 
    {
        on_event_ = nullptr;
        auto copy = conns_;
        for (auto* c : copy) c->Shutdown(true);
        conns_.clear();
    }

    /// @brief 这个 handler 是否接管该请求：开关 + GET + URI 精确匹配 + 升级头
    bool WebSocketServer::CanHandle(HttpRequest& req) 
    {
        if (!enabled_) return false;
        if (req.method() != Method::kGet) return false;
        if (req.path() != uri_) return false;
        if (!req.isUpgrade()) return false;
        // 有 Key 才可能算出正确的 Accept，否则交给下游 handler 处理
        return req.hasHeader("Sec-WebSocket-Key");
    }

    /// @brief 完成握手：校验 → 算 Accept → 101 升级
    void WebSocketServer::HandleRequest(HttpRequest& req) 
    {
        if (!req.hasHeader("Sec-WebSocket-Version") || !req.hasHeader("Sec-WebSocket-Key")) {
            req.Send(400, "text/plain", "Bad WebSocket handshake");
            return;
        }
        // 只支持 RFC 6455（version 13）；按规范回一个 Sec-WebSocket-Version: 13
        if (req.header("Sec-WebSocket-Version") != "13") {
            auto* r = new BasicResponse(400, "text/plain", "Unsupported WebSocket version");
            r->AddHeader("Sec-WebSocket-Version", "13");
            req.Send(r);
            return;
        }

        // Accept = base64(sha1(key + GUID))，由 L3 的 Handshake 模块实现
        std::string accept = WebSocketAcceptKey(req.header("Sec-WebSocket-Key"));
        if (accept.empty()) {
            req.Send(500, "text/plain", "Handshake failed");
            return;
        }

        std::vector<Header> headers;
        headers.push_back({"Sec-WebSocket-Accept", accept});
        if (req.hasHeader("Sec-WebSocket-Protocol")) {
            // 原样回显：单协议场景下等价于“接受客户端提议”
            headers.push_back({"Sec-WebSocket-Protocol", req.header("Sec-WebSocket-Protocol")});
        }
        // Upgrade 之后连接所有权移交给 WebSocketServer（HttpSession 退出轮转）
        req.Upgrade(std::move(headers), this);
    }

    /// @brief 升级完成后，接管连接并创建 WebSocketConnection
    /// @param leftover 握手请求之后的剩余字节（通常已经带了第一帧）
    void WebSocketServer::Attach(ITransport* transport, std::string leftover) 
    {
        auto* conn = new WebSocketConnection(transport, this, next_id_++);
        conns_.push_back(conn);
        conn->Start();
        if (on_event_) on_event_(*conn, WsEvent::kOpen, nullptr, 0);
        // 握手包里很可能已经跟着第一帧，等 kOpen 之后才交付。
        // @important 业务在 kOpen 里可能立刻 Close（甚至 Shutdown → Detach → delete），
        //   所以交付 leftover 之前必须重新确认 conn 还活着 —— 不能信任上面的指针。
        if (std::find(conns_.begin(), conns_.end(), conn) != conns_.end()) {
            conn->FeedInitial(std::move(leftover));
        }
    }

    /// @brief 从列表里摘掉并销毁；可重入（不在列表里就直接返回）
    /// @note 先用 membership 判定做闸门：Shutdown 与 ClosedThunk 可能先后
    ///       进来两次，第二次必须什么都不做，否则会 double delete。
    void WebSocketServer::Detach(WebSocketConnection* conn) 
    {
        auto it = std::find(conns_.begin(), conns_.end(), conn);
        if (it == conns_.end()) return;
        conns_.erase(it);
        if (on_event_) on_event_(*conn, WsEvent::kClose, nullptr, 0);
        delete conn;
    }

    size_t WebSocketServer::Count() const { return conns_.size(); }

    // 按 id 查连接；找不到返回 nullptr（调用方必须判空，连接随时可能被回收）
    WebSocketConnection* WebSocketServer::Client(uint16_t id) 
    {
        for (auto* c : conns_) {
            if (c->id() == id) return c;
        }
        return nullptr;
    }

    void WebSocketServer::TextAll(const std::string& msg) 
    {
        auto copy = conns_;
        for (auto* c : copy) c->SendText(msg);
    }

    void WebSocketServer::BinaryAll(const std::string& msg) 
    {
        auto copy = conns_;
        for (auto* c : copy) c->SendBinary(msg);
    }

    void WebSocketServer::PingAll() 
    {
        auto copy = conns_;
        for (auto* c : copy) c->Ping();
    }

    void WebSocketServer::CloseAll(uint16_t code, const char* reason) 
    {
        auto copy = conns_;
        for (auto* c : copy) c->Close(code, reason);
    }

}  // namespace aw
