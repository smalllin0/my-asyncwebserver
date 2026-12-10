#include "Handshake.h"

#include <cstdlib>
#include <cstring>

#include "esp_random.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"

namespace aw {

    namespace {

        constexpr const char* kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

        /// @brief 确认 PSA 初始化
        void EnsurePsa() 
        {
            static const bool once = (psa_crypto_init() == PSA_SUCCESS);
            (void)once;
        }

    }  // namespace

    /// @brief Base64 编码
    std::string Base64Encode(const uint8_t* data, size_t len) 
    {
        if (!data || len == 0) return {};
        size_t need = 0;
        if (mbedtls_base64_encode(nullptr, 0, &need, data, len) != 0) return {};
        std::string out(need, '\0');
        size_t written = 0;
        if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()), out.size(), &written, data, len) != 0) {
            return {};
        }
        out.resize(written);
        return out;
    }

    /// @brief 生成握手的 Sec-WebSocket-Accept 头
    std::string WebSocketAcceptKey(const std::string& client_key) 
    {
        EnsurePsa();
        std::string src = client_key + kWsGuid;

        uint8_t digest[32] = {};
        size_t  digest_len = 0;
        if (psa_hash_compute(PSA_ALG_SHA_1,
                            reinterpret_cast<const uint8_t*>(src.data()), src.size(),
                            digest, sizeof(digest), &digest_len) != PSA_SUCCESS) {
            return {};
        }
        return Base64Encode(digest, digest_len);
    }

    /// @brief 创建一个 WebSocket 握手随机密钥
    std::string WebSocketMakeKey() 
    {
        uint8_t raw[16];
        if (!RandomBytes(raw, sizeof(raw))) return {};
        return Base64Encode(raw, sizeof(raw));
    }

    /// @brief 获取指定长度随机字节数据
    bool RandomBytes(void* out, size_t len) 
    {
        if (!out || len == 0) return false;
        auto* p = static_cast<uint8_t*>(out);
        size_t i = 0;
        while (i < len) {
            uint32_t v = esp_random();
            size_t n = (len - i) < 4 ? (len - i) : 4;
            std::memcpy(p + i, &v, n);
            i += n;
        }
        return true;
    }

}  // namespace aw
