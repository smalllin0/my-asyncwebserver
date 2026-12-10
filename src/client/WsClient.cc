#include "aw/WsClient.h"

#include <algorithm>
#include <cstring>

#include "aw/HttpSerializer.h"
#include "esp_log.h"
#include "../server/Handshake.h"

#ifndef CONFIG_MY_AW_WS_MAX_MESSAGE_KB
#define CONFIG_MY_AW_WS_MAX_MESSAGE_KB 16
#endif
#ifndef CONFIG_MY_AW_WS_FRAME_KB
#define CONFIG_MY_AW_WS_FRAME_KB 4
#endif

#define TAG "AW-WSC"

namespace aw {

using net::kWriteCopy;

    namespace {

        // 换算成字节
        constexpr size_t kMaxMessage = static_cast<size_t>(CONFIG_MY_AW_WS_MAX_MESSAGE_KB) * 1024;
        constexpr size_t kMaxFrame   = static_cast<size_t>(CONFIG_MY_AW_WS_FRAME_KB) * 1024;

        /// @brief 把一帧的载荷解掩码后**追加**到 dst（容量复用，不额外分配）
        /// @note 每个帧都带自己的 mask 键，掩码相位从本帧载荷起点重算，
        ///       所以往累积缓冲尾部直接写即可，不用先拼临时串。
        void AppendUnmasked(std::string& dst, const WsFrame& frame) 
        {
            if (!frame.len) return;
            const size_t old = dst.size();
            dst.resize(old + frame.len);
            uint8_t* out = reinterpret_cast<uint8_t*>(dst.data()) + old;
            if (frame.masked) {
                WsUnmask(out, frame.payload, frame.len, frame.mask);
            } else {
                std::memcpy(out, frame.payload, frame.len);
            }
        }

        /// @brief 覆盖式加载载荷到 dst 中：clear 不释放 capacity，正好复用同一块缓冲
        /// @note 当"上一条是大消息 —— 4K，这条很小 —— < 1K"时，释放缓冲区，避免浪费。
        void LoadPayload(std::string& dst, const WsFrame& frame) 
        {
            if (dst.capacity() > 4096 && dst.capacity() > frame.len * 4) {
                std::string().swap(dst);
            }
            dst.clear();
            AppendUnmasked(dst, frame);
        }

    }  // namespace


    WsClient::WsClient(ITransport* transport, std::string host, std::string path, bool owns_transport)
        : transport_(transport)
        , owns_(owns_transport)
        , host_(std::move(host))
        , path_(std::move(path)) 
    {
        HttpLimits limits;
        limits.max_head      = 8192;
        limits.max_aggregate = 8192;
        parser_.Init(Direction::kResponse, limits);
    }

    WsClient::~WsClient() 
    {
        if (transport_) {
            transport_->DataCallback(nullptr, nullptr);
            transport_->ClosedCallback(nullptr, nullptr);
        }
        if (owns_ && transport_) delete transport_;
        transport_ = nullptr;
    }

    /// @brief 添加自定义额外头
    void WsClient::SetHeader(std::string name, std::string value) 
    {
        extra_headers_.push_back({std::move(name), std::move(value)});
    }

    /// @brief 数据接收回调
    void WsClient::DataThunk(void* ctx, const uint8_t* data, size_t len) 
    {
        static_cast<WsClient*>(ctx)->OnData(data, len);
    }

    /// @brief 发送池空回调
    void WsClient::DrainThunk(void* ctx) 
    {
        static_cast<WsClient*>(ctx)->Pump();
    }

    /// @brief 连接关闭回调
    void WsClient::ClosedThunk(void* ctx) 
    {
        auto* self = static_cast<WsClient*>(ctx);
        self->open_ = false;
        if (self->on_event_) self->on_event_(*self, WsClientEvent::kClose, nullptr, 0);
    }

    /// @brief 启动客户端，连接服务器
    void WsClient::Start() {
        if (!transport_) {
            if (on_event_) on_event_(*this, WsClientEvent::kError, nullptr, 0);
            return;
        }
        key_ = WebSocketMakeKey();
        if (key_.empty()) {
            if (on_event_) on_event_(*this, WsClientEvent::kError, nullptr, 0);
            return;
        }

        HttpMessage req;
        req.is_request = true;
        req.method     = Method::kGet;
        req.target     = path_.empty() ? "/" : path_;
        req.ParseTarget();

        // 使用 AddHeader 利用槽
        req.AddHeader("Host", host_);
        req.AddHeader("Upgrade", "websocket");
        req.AddHeader("Connection", "Upgrade");
        req.AddHeader("Sec-WebSocket-Key", key_);
        req.AddHeader("Sec-WebSocket-Version", "13");

        std::string out = BuildRequestHead(req, true, extra_headers_);

        transport_->DataCallback(&WsClient::DataThunk, this);
        transport_->DrainCallback(&WsClient::DrainThunk, this);
        transport_->ClosedCallback(&WsClient::ClosedThunk, this);

        if (!transport_->Append(out.data(), out.size(), kWriteCopy)) {
            if (on_event_) on_event_(*this, WsClientEvent::kError, nullptr, 0);
            return;
        }
        transport_->Flush();
    }

    /// @brief 数据接收处理
    void WsClient::OnData(const uint8_t* data, size_t len) {
        if (!transport_) return;

        if (!handshake_done_) {
            HttpParser::Result r = parser_.Feed(data, len);
            if (r == HttpParser::Result::kError) {
                Fail(1002, "bad handshake");
                return;
            }
            if (r != HttpParser::Result::kHeadDone && r != HttpParser::Result::kDone) return;

            const HttpMessage& msg = parser_.Message();
            const std::string* accept = msg.FindHeader("Sec-WebSocket-Accept");
            const std::string* upgrade = msg.FindHeader("Upgrade");
            if (msg.status != 101 || !accept || !upgrade) {
                ESP_LOGW(TAG, "握手被拒绝: %d", msg.status);
                Fail(1002, "handshake rejected");
                return;
            }
            if (*accept != WebSocketAcceptKey(key_)) {
                ESP_LOGW(TAG, "Sec-WebSocket-Accept 校验失败");
                Fail(1002, "bad accept key");
                return;
            }

            handshake_done_ = true;
            open_           = true;
            std::string rest = parser_.TakeRemaining();
            if (on_event_) on_event_(*this, WsClientEvent::kOpen, nullptr, 0);
            if (!rest.empty()) {
                FeedRaw(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
            }
            return;
        }

        FeedRaw(data, len);
    }

    /// @brief 解析收到的数据
    void WsClient::FeedRaw(const uint8_t* data, size_t len) 
    {
        const bool buf_empty = in_buf_.empty();
        if (!buf_empty) in_buf_.append(reinterpret_cast<const char*>(data), len);

        const uint8_t* base  = buf_empty ? data : reinterpret_cast<const uint8_t*>(in_buf_.data());
        const size_t   avail = buf_empty ? len : in_buf_.size();

        size_t off = 0;
        for (;;) {
            if (avail - off < 2) break;

            WsFrame frame{};
            size_t  used = 0;
            WsError err  = WsError::kNone;
            auto st = WsDecode(base + off, avail - off, frame, used, false, err);
            if (st == WsDecodeStatus::kNeedMore) break;
            if (st == WsDecodeStatus::kError) {
                if (!buf_empty) in_buf_.erase(0, off);
                Fail(1002, "protocol error");
                return;
            }
            ProcessFrame(frame);
            off += used;
            if (!open_) {
                if (!buf_empty) in_buf_.erase(0, off);
                return;
            }
        }

        if (buf_empty) {
            if (off < avail) in_buf_.assign(reinterpret_cast<const char*>(base) + off, avail - off);
        } else if (off) {
            in_buf_.erase(0, off);
        }

        // 拦截"声明了超大长度却永远凑不齐"的帧
        if (in_buf_.size() > kMaxMessage + 16) {
            Fail(1009, "message too big");
        }
    }

    /// @brief 处理一个帧
    void WsClient::ProcessFrame(const WsFrame& frame) 
    {
        switch (frame.opcode) 
        {
          case static_cast<uint8_t>(WsOpcode::kContinuation): {
            if (!in_fragmented_) {
                Fail(1002, "unexpected continuation");
                return;
            }
            if (msg_buf_.size() + frame.len > kMaxMessage) {
                Fail(1009, "message too big");
                return;
            }
            AppendUnmasked(msg_buf_, frame);    // 直接解掩码进累积缓冲
            if (frame.fin) {
                in_fragmented_ = false;
                Dispatch(msg_opcode_, reinterpret_cast<const uint8_t*>(msg_buf_.data()), msg_buf_.size());
            }
            return;
          }
          case static_cast<uint8_t>(WsOpcode::kText):
          case static_cast<uint8_t>(WsOpcode::kBinary): {
            if (in_fragmented_) {
                Fail(1002, "nested data frame");
                return;
            }
            if (frame.fin) {
                const uint8_t* p = frame.payload;
                size_t         n = frame.len;
                if (frame.masked) {          // 理论上不会发生，保底处理
                    LoadPayload(payload_buf_, frame);
                    p = reinterpret_cast<const uint8_t*>(payload_buf_.data());
                }
                Dispatch(frame.opcode, p, n);
            } else {
                msg_opcode_    = frame.opcode;
                LoadPayload(msg_buf_, frame);
                in_fragmented_ = true;
            }
            return;
          }
          case static_cast<uint8_t>(WsOpcode::kPing): {
            std::string payload;
            LoadPayload(payload, frame);
            Enqueue(static_cast<uint8_t>(WsOpcode::kPong), std::move(payload), true);
            Pump();
            return;
          }
          case static_cast<uint8_t>(WsOpcode::kPong):
            if (on_event_) {
                const uint8_t* p = frame.payload;
                if (frame.masked) {
                    LoadPayload(payload_buf_, frame);
                    p = reinterpret_cast<const uint8_t*>(payload_buf_.data());
                }
                on_event_(*this, WsClientEvent::kPong, p, frame.len);
            }
            return;
          case static_cast<uint8_t>(WsOpcode::kClose): {
            open_ = false;
            uint16_t code = 1000;
            // 只需要前 2 字节的关闭码；掩码时解前两字节即可
            if (frame.len >= 2) {
                if (frame.masked) {
                    code = static_cast<uint16_t>(
                        ((frame.payload[0] ^ frame.mask[0]) << 8) |
                        (frame.payload[1] ^ frame.mask[1]));
                } else {
                    code = static_cast<uint16_t>(
                        (static_cast<uint8_t>(frame.payload[0]) << 8) |
                        static_cast<uint8_t>(frame.payload[1]));
                }
            }
            close_code_ = code;
            if (on_event_) on_event_(*this, WsClientEvent::kClose, nullptr, 0);
            Shutdown();
            return;
          }
          default:
            Fail(1002, "unknown opcode");
            return;
        }
    }

    /// @brief 分发帧数据
    void WsClient::Dispatch(uint8_t opcode, const uint8_t* data, size_t len) 
    {
        if (!on_event_) return;
        auto ev = opcode == static_cast<uint8_t>(WsOpcode::kText) ? WsClientEvent::kText : WsClientEvent::kBinary;
        on_event_(*this, ev, data, len);
    }

    /// @brief 将一条数据添加到发送队列
    /// @note 控制帧不受队列长度限制
    void WsClient::Enqueue(uint8_t opcode, std::string payload, bool control) 
    {
        if (!control && queue_.size() >= 8) return;
        Outgoing out{};
        out.opcode  = opcode;
        out.payload = std::move(payload);
        out.control = control;
        queue_.push_back(std::move(out));
    }

    /// @brief 数据发送泵推进器
    void WsClient::Pump() 
    {
        if (!transport_) return;

        std::string frame;
        for (;;) {
        if (has_inflight_) {
            // 纯 COPY（不带 MORE）：Append 内部会立即 Flush，lwIP 当场把源缓冲
            // 拷进 pbuf，所以 inflight_ 的双缓冲轮转不必活到 ACK。若带 MORE，
            // 自动 Flush 被抑制、拷贝推迟到队列排空，一帧积压多帧时前帧的
            // buffer 已轮转覆写 —— 这正是服务端要上 TxSlot 槽位池的原因。
            if (!transport_->Append(inflight_.payload.data() + inflight_.offset,
                                    inflight_.payload.size() - inflight_.offset,
                                    kWriteCopy)) {
                return;
            }
                has_inflight_ = false;
                if (!queue_.empty()) {
                    auto& m = queue_.front();
                    m.offset += inflight_.len;
                    if (m.offset >= m.payload.size()) {
                        bool close_after = m.close_after;
                        queue_.pop_front();
                        if (close_after) {
                            transport_->Flush();
                            Shutdown();
                            return;
                        }
                    }
                }
                continue;
            }

            if (queue_.empty()) {
                transport_->Flush();
                return;
            }

            Outgoing& m = queue_.front();
            size_t remain = m.payload.size() - m.offset;
            size_t n = remain > kMaxFrame ? kMaxFrame : remain;
            bool fin = (m.offset + n == m.payload.size());

            uint8_t mask[4];
            if (!RandomBytes(mask, sizeof(mask))) {
                queue_.pop_front();
                continue;
            }

            // 客户端帧带掩码，WsFrameSize(n, true) 已把 4 字节掩码键算进去
            frame.assign(WsFrameSize(n, true), '\0');
            size_t written = WsEncode(reinterpret_cast<uint8_t*>(frame.data()), frame.size(),
                                    fin, m.offset == 0 ? m.opcode : 0x00, true, mask,
                                    reinterpret_cast<const uint8_t*>(m.payload.data()), n);
            if (written == 0) {
                queue_.pop_front();
                continue;
            }
            frame.resize(written);

            inflight_.payload.swap(frame);
            inflight_.offset = 0;
            inflight_.len    = n;
            has_inflight_    = true;
        }
    }

    void WsClient::SendText(const std::string& msg) 
    {
        Enqueue(static_cast<uint8_t>(WsOpcode::kText), msg, false);
        Pump();
    }

    void WsClient::SendBinary(const std::string& msg) 
    {
        Enqueue(static_cast<uint8_t>(WsOpcode::kBinary), msg, false);
        Pump();
    }

    void WsClient::Ping(const uint8_t* data, size_t len) 
    {
        if (len > kWsMaxControlPayload) len = kWsMaxControlPayload;
        Enqueue(static_cast<uint8_t>(WsOpcode::kPing),
                std::string(reinterpret_cast<const char*>(data), len), true);
        Pump();
    }

    void WsClient::Close(uint16_t code, const char* reason) 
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
        Outgoing out{};
        out.opcode      = static_cast<uint8_t>(WsOpcode::kClose);
        out.payload     = std::move(payload);
        out.control     = true;
        out.close_after = true;
        queue_.push_back(std::move(out));
        Pump();
    }

    /// @brief 失败处理
    void WsClient::Fail(uint16_t close_code, const char* reason) 
    {
        if (on_event_) on_event_(*this, WsClientEvent::kError, nullptr, 0);
        if (open_) Close(close_code, reason);
        else open_ = false;
    }

    void WsClient::Shutdown() 
    {
        open_ = false;
        if (!transport_) return;
        transport_->DataCallback(nullptr, nullptr);
        transport_->DrainCallback(nullptr, nullptr);
        transport_->ClosedCallback(nullptr, nullptr);
        transport_->Close();
        if (owns_) {
            delete transport_;
            owns_ = false;
        }
        transport_ = nullptr;
    }

}  // namespace aw
