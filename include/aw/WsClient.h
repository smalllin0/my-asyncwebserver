#ifndef AW_WS_CLIENT_H_
#define AW_WS_CLIENT_H_

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "aw/HttpParser.h"
#include "ITransport.h"
#include "aw/WsCodec.h"

namespace aw {

    using net::ITransport;

    class WsClient;

    /// @brief 客户端事件
    enum class WsClientEvent : uint8_t { 
        kOpen, 
        kClose, 
        kText, 
        kBinary, 
        kPong, 
        kError 
    };

    using WsClientHandler = std::function<void(WsClient&, WsClientEvent,
                                            const uint8_t*, size_t)>;

    /// @brief WebSocket 客户端
    class WsClient {
    public:
        /// @param host 用于 Host 头与握手校验（可含端口）
        WsClient(ITransport* transport, std::string host, std::string path,
                bool owns_transport = false);
        ~WsClient();

        void OnEvent(WsClientHandler fn) { on_event_ = std::move(fn); }
        void SetHeader(std::string name, std::string value);

        /// @brief 发握手；结果为异步，成功与否通过 kOpen / kError 事件给出
        void Start();

        void SendText(const std::string& msg);
        void SendBinary(const std::string& msg);
        void Ping(const uint8_t* data = nullptr, size_t len = 0);
        void Close(uint16_t code = 1000, const char* reason = nullptr);

        bool IsOpen() const { return open_; }
        uint16_t closeCode() const { return close_code_; }

    private:
        void OnData(const uint8_t* data, size_t len);
        void FeedRaw(const uint8_t* data, size_t len);
        void ProcessFrame(const WsFrame& frame);
        /// @param data 解掩码后的载荷：未掩码单帧时直接指向输入缓冲（零拷贝），
        ///             掩码帧/分片帧指向 payload_buf_ / msg_buf_；仅回调内有效
        void Dispatch(uint8_t opcode, const uint8_t* data, size_t len);
        void Enqueue(uint8_t opcode, std::string payload, bool control);
        void Pump();
        void Fail(uint16_t close_code, const char* reason);
        void Shutdown();

        static void DataThunk(void* ctx, const uint8_t* data, size_t len);
        static void DrainThunk(void* ctx);
        static void ClosedThunk(void* ctx);

        struct Outgoing {
            std::string payload;
            size_t      offset{0};
            size_t      len{0};
            uint8_t     opcode{0};
            bool        control{false};
            bool        close_after{false};
        };

        ITransport*     transport_{nullptr};    // 底层的传统接口（字节流抽象）
        bool            owns_{false};           // 是否拥有 transport_（要不要自己delete)
        std::string     host_;                  // Host头、校验
        std::string     path_;                  // 请求路径
        std::string     key_;                   // sec-websocket-key
        std::vector<Header> extra_headers_;     // 自定义额外的头部

        HttpParser      parser_;                // 解析 101 响应
        bool            handshake_done_{false}; // 是否握手完成，进入数据阶段
        bool            open_{false};           // socket是否可用
        uint16_t        close_code_{0};         // 对端给的关闭码

        std::string     in_buf_;                // 跨段的半帧残留（典型只有帧头几字节）
        std::string     msg_buf_;               // 分片数据缓冲区
        std::string     payload_buf_;           // 单帧载荷解掩码的目标（复用容量）
        uint8_t         msg_opcode_{0};         // 分片前的帧头opcode
        bool            in_fragmented_{false};  // 是否分片

        bool                    has_inflight_{false};   // 是否有正在发送的帧
        Outgoing                inflight_{};            // 正在发送的帧
        std::deque<Outgoing>    queue_;                 // 消息队列

        WsClientHandler         on_event_;              // 业务事件处理器
    };

}  // namespace aw

#endif  // AW_WS_CLIENT_H_
