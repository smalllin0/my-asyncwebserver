#include "aw/WsCodec.h"

#include <cstring>

namespace aw {

    namespace {

        /// @brief 是否为有效的操作码
        bool IsValidOpcode(uint8_t opcode) {
            switch (opcode) {
                case 0x0: case 0x1: case 0x2:
                case 0x8: case 0x9: case 0xA:
                    return true;
                default:
                    return false;
            }
        }

        /// @brief 帧头大小
        size_t HeaderSize(size_t payload_len, bool mask) {
            size_t len_bytes = payload_len < 126 ? 0 : (payload_len <= 0xFFFF ? 2 : 8);
            return 1 + 1 + len_bytes + (mask ? 4 : 0);
        }

    }  // namespace

    size_t WsFrameSize(size_t payload_len, bool mask) { return HeaderSize(payload_len, mask) + payload_len; }

    /// @brief 编码一帧数据
    size_t WsEncode(uint8_t* out, size_t cap, bool fin, uint8_t opcode, bool mask, const uint8_t mask_key[4], const uint8_t* payload, size_t len) {
        if (!out) return 0;
        if (WsIsControl(opcode) && len > kWsMaxControlPayload) return 0;
        if (mask && !mask_key) return 0;
        if (len && !payload) return 0;

        size_t total = HeaderSize(len, mask) + len;
        if (cap < total) return 0;

        uint8_t* p = out;
        *p++ = static_cast<uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0F));

        uint8_t mask_bit = mask ? 0x80 : 0x00;
        if (len < 126) {
            *p++ = static_cast<uint8_t>(mask_bit | len);
        } else if (len <= 0xFFFF) {
            *p++ = static_cast<uint8_t>(mask_bit | 126);
            *p++ = static_cast<uint8_t>((len >> 8) & 0xFF);
            *p++ = static_cast<uint8_t>(len & 0xFF);
        } else {
            *p++ = static_cast<uint8_t>(mask_bit | 127);
            uint64_t l = static_cast<uint64_t>(len);
            for (int i = 7; i >= 0; --i) {
                *p++ = static_cast<uint8_t>((l >> (i * 8)) & 0xFF);
            }
        }

        if (mask) {
            std::memcpy(p, mask_key, 4);
            p += 4;
            for (size_t i = 0; i < len; ++i) {
                p[i] = payload[i] ^ mask_key[i & 0x03];
            }
        } else if (len) {
            std::memcpy(p, payload, len);
        }

        return total;
    }

    /// @brief 解码 WebSocket 帧头
    WsDecodeStatus WsDecodeHeader(const uint8_t* buf, size_t len, WsFrame& out, size_t& hdr_len, bool expect_masked, WsError& err) {
        hdr_len = 0;
        err     = WsError::kNone;

        if (len < 2) return WsDecodeStatus::kNeedMore;

        uint8_t b0 = buf[0];
        uint8_t b1 = buf[1];

        if ((b0 & 0x70) != 0) {
            err = WsError::kReservedBits;
            return WsDecodeStatus::kError;
        }

        uint8_t opcode = b0 & 0x0F;
        if (!IsValidOpcode(opcode)) {
            err = WsError::kUnknownOpcode;
            return WsDecodeStatus::kError;
        }

        bool fin    = (b0 & 0x80) != 0;
        bool masked = (b1 & 0x80) != 0;
        uint8_t len7 = b1 & 0x7F;

        if (masked != expect_masked) {
            err = WsError::kMaskMismatch;
            return WsDecodeStatus::kError;
        }

        size_t pos = 2;
        uint64_t payload_len = len7;

        if (len7 == 126) {
            if (pos + 2 > len) return WsDecodeStatus::kNeedMore;
            payload_len = (static_cast<uint64_t>(buf[pos]) << 8) | buf[pos + 1];
            pos += 2;
        } else if (len7 == 127) {
            if (pos + 8 > len) return WsDecodeStatus::kNeedMore;
            payload_len = 0;
            if (buf[pos] & 0x80) {
                err = WsError::kBadLength;
                return WsDecodeStatus::kError;
            }
            for (int i = 0; i < 8; ++i) payload_len = (payload_len << 8) | buf[pos + i];
            pos += 8;
        }

        if (WsIsControl(opcode)) {
            if (payload_len > kWsMaxControlPayload) {
                err = WsError::kControlTooLong;
                return WsDecodeStatus::kError;
            }
            if (!fin) {
                err = WsError::kControlFragmented;
                return WsDecodeStatus::kError;
            }
        }

        if (masked) {
            if (pos + 4 > len) return WsDecodeStatus::kNeedMore;
            std::memcpy(out.mask, buf + pos, 4);
            pos += 4;
        }

        // payload_len 已用 uint64 承载，转回 size_t 前先夹一下，避免 32 位平台溢出
        if (payload_len > static_cast<uint64_t>(SIZE_MAX) - pos) {
            err = WsError::kBadLength;
            return WsDecodeStatus::kError;
        }

        out.fin     = fin;
        out.opcode  = opcode;
        out.masked  = masked;
        out.payload = nullptr;          // 只看帧头，载荷不在这里给
        out.len     = static_cast<size_t>(payload_len);
        hdr_len     = pos;
        return WsDecodeStatus::kHeader;
    }

    /// @brief 解码 WebSocket 帧
    WsDecodeStatus WsDecode(const uint8_t* buf, size_t len, WsFrame& out, size_t& used, bool expect_masked, WsError& err) {
        used = 0;

        size_t head_len = 0;
        auto st = WsDecodeHeader(buf, len, out, head_len, expect_masked, err);
        if (st != WsDecodeStatus::kHeader) return st;

        if (head_len + out.len > len) {
            out.payload = nullptr;
            out.len     = 0;
            return WsDecodeStatus::kNeedMore;
        }

        out.payload = buf + head_len;
        used        = head_len + out.len;
        return WsDecodeStatus::kFrame;
    }

    /// @brief 解码数据
    void WsUnmask(uint8_t* dst, const uint8_t* src, size_t len, const uint8_t mask[4]) 
    {
        for (size_t i = 0; i < len; ++i) {
            dst[i] = src[i] ^ mask[i & 0x03];
        }
    }

}  // namespace aw
