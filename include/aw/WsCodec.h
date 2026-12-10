#ifndef AW_WS_CODEC_H_
#define AW_WS_CODEC_H_

// ============================================================
// L2：WebSocket 帧编解码（RFC 6455）
// ------------------------------------------------------------
// 客户端发出的帧必须带掩码，服务端发出的帧必须不带。
// 所以这里把 mask 当参数，双端共用同一份实现。
// ============================================================

#include <cstddef>
#include <cstdint>

namespace aw {

    /// @brief WebSocket 帧操作码
    enum class WsOpcode : uint8_t {
        kContinuation = 0x0,    // 延续帧
        kText         = 0x1,    // 文本帧
        kBinary       = 0x2,    // 二进制帧
        kClose        = 0x8,    // 关闭帧
        kPing         = 0x9,    // Ping 帧
        kPong         = 0xA,    // Pong 帧
    };

    constexpr size_t kWsMaxControlPayload = 125;

    /// @brief 帧头最大字节数：2（固定）+ 8（64 位长度）+ 4（掩码键）
    /// @note 上层攒帧头时按这个上界分配就够，不必按帧长留缓冲
    constexpr size_t kWsMaxHeader = 14;

    /// @brief 是否为控制帧（0x8~0xF：close / ping / pong）
    constexpr bool WsIsControl(uint8_t opcode) { return (opcode & 0x08) != 0; }

    struct WsFrame {
        bool           fin{false};          // 最后一个帧
        uint8_t        opcode{0};           // 操作码
        bool           masked{false};       // 是否带掩码
        uint8_t        mask[4]{};           // 掩码
        const uint8_t* payload{nullptr};    // 指向输入缓冲；masked 时未解掩码
        size_t         len{0};              // 载荷长度
    };

    /// @brief WebSocket 帧解码状态
    enum class WsDecodeStatus : uint8_t { 
        kNeedMore,      // 需要更多数据
        kHeader,        // 帧头解析完成
        kFrame,         // 解析完成
        kError          // 解析错误
    };

    enum class WsError : uint8_t {
        kNone = 0,
        kReservedBits,      // RSV1..3 非 0（未协商扩展）
        kUnknownOpcode,     // 未知的操作码
        kControlTooLong,    // 控制帧载荷 > 125
        kControlFragmented, // 控制帧 FIN=0
        kMaskMismatch,      // 该带掩码/不该带掩码与实际不符
        kBadLength,         // 64 位长度最高位为 1
        kProtocol,          // 帧序/分片状态错误（由上层判定，便于统一关闭码）
    };

    /// @brief 编码后整帧长度（帧头 + 载荷；mask=true 时额外含 4 字节掩码键）
    /// @note 与 WsEncode 的实际写入字节数严格一致，可直接用作缓冲区长度的上界
    size_t WsFrameSize(size_t payload_len, bool mask = false);

    /// @brief 编码一帧到 out
    /// @param mask_key 4 字节掩码键；mask=false 时忽略
    /// @return 写入的字节数；out 容量不足或参数非法返回 0
    size_t WsEncode(uint8_t* out, size_t cap, bool fin, uint8_t opcode, bool mask,
                    const uint8_t mask_key[4], const uint8_t* payload, size_t len);

    /// @brief 只解帧头，不等载荷
    /// @param expect_masked true 表示“我是服务端，收到的帧必须带掩码”
    /// @param hdr_len 输出：帧头字节数（kHeader 时有效，2..kWsMaxHeader）
    /// @note 成功时 out 的 fin/opcode/masked/mask/len 有效，payload 为 nullptr。
    ///       len 是**载荷总长**，控制帧的 125 上限与 FIN 约束在这里就校验掉，
    ///       调用方拿到 len 后可以直接按它分配落点。
    WsDecodeStatus WsDecodeHeader(const uint8_t* buf, size_t len, WsFrame& out,
                                  size_t& hdr_len, bool expect_masked, WsError& err);

    /// @brief 解一帧（帧头 + 载荷一次到位）
    /// @param expect_masked true 表示“我是服务端，收到的帧必须带掩码”
    /// @param used 输出：本帧占用的字节数（kFrame 时有效）
    /// @note payload 指回 buf，若 masked 为 true 需调用方用 WsUnmask 解掩码
    /// @note 实现上就是 WsDecodeHeader + “载荷到齐了吗”，两处逻辑不会分叉
    WsDecodeStatus WsDecode(const uint8_t* buf, size_t len, WsFrame& out, size_t& used,
                            bool expect_masked, WsError& err);

    /// @brief 解掩码（dst 可以与 src 相同）
    void WsUnmask(uint8_t* dst, const uint8_t* src, size_t len, const uint8_t mask[4]);

}  // namespace aw

#endif  // AW_WS_CODEC_H_
