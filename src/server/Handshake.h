#ifndef AW_HANDSHAKE_H_
#define AW_HANDSHAKE_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace aw {

    /// @brief 计算 Sec-WebSocket-Accept 的期望值
    ///        base64(SHA1(client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
    std::string WebSocketAcceptKey(const std::string& client_key);

    /// @brief 生成 Sec-WebSocket-Key（16 字节随机数的 base64）
    std::string WebSocketMakeKey();

    /// @brief base64 编码
    std::string Base64Encode(const uint8_t* data, size_t len);

    /// @brief 填充随机数
    bool RandomBytes(void* out, size_t len);

}  // namespace aw

#endif  // AW_HANDSHAKE_H_
