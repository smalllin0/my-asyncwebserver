#include "WebAuthentication.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include "Handshake.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"

namespace aw {

    namespace {

        /// @brief 初始化 PSA 加密库
        void EnsurePsa() {
            static const bool once = (psa_crypto_init() == PSA_SUCCESS);
            (void)once;
        }

        /// @brief 将字节数组转换为十六进制字符串
        std::string ToHex(const uint8_t* data, size_t len) 
        {
            static const char kHex[] = "0123456789abcdef";
            std::string out;
            out.resize(len * 2);
            for (size_t i = 0; i < len; ++i) {
                out[i * 2]     = kHex[data[i] >> 4];
                out[i * 2 + 1] = kHex[data[i] & 0x0F];
            }
            return out;
        }

        /// @brief 计算字符串的 MD5 哈希值
        std::string Md5(const std::string& in) 
        {
            EnsurePsa();
            uint8_t digest[16] = {};
            size_t  len = 0;
            if (psa_hash_compute(PSA_ALG_MD5,
                                reinterpret_cast<const uint8_t*>(in.data()), in.size(),
                                digest, sizeof(digest), &len) != PSA_SUCCESS || len != 16) {
                return {};
            }
            return ToHex(digest, len);
        }

        /// @brief 生成指定字节数的随机十六进制字符串
        std::string RandomHex(size_t bytes) 
        {
            uint8_t buf[16];
            if (bytes > sizeof(buf)) bytes = sizeof(buf);
            if (!RandomBytes(buf, bytes)) return {};
            return ToHex(buf, bytes);
        }

        /// @brief 删除字符串两端的空白字符
        std::string Trim(const std::string& str) {
            size_t begin = 0;
            size_t end = str.size();
            while (begin < end && std::isspace(static_cast<unsigned char>(str[begin]))) ++begin;
            while (end > begin && std::isspace(static_cast<unsigned char>(str[end - 1]))) --end;
            return str.substr(begin, end - begin);
        }

    }  // namespace

    /// @brief 检查 HTTP Basic 认证是否通过
    bool CheckBasic(const char* token, const char* username, const char* password) 
    {
        if (!token || !username || !password) return false;

        std::string plain = std::string(username) + ":" + password;
        std::string expect = Base64Encode(reinterpret_cast<const uint8_t*>(plain.data()),
                                        plain.size());
        if (expect.empty()) return false;

        size_t n = std::strlen(token);
        if (n != expect.size()) return false;
        uint8_t diff = 0;
        for (size_t i = 0; i < n; ++i) {
            diff |= static_cast<uint8_t>(token[i] ^ expect[i]);
        }
        return diff == 0;
    }

    /// @brief 检查 HTTP Digest 认证是否通过
    bool CheckDigest(const char* params, const char* method, const char* username, const char* password, const char* realm, bool password_is_hash) 
    {
        if (!params || !method || !username || !password) return false;

        std::string header = params;
        header += ",";

        std::string got_user, got_realm, got_nonce, got_uri, got_response;
        std::string got_qop, got_nc, got_cnonce;

        size_t pos = 0;
        while (pos < header.size()) {
            size_t comma = header.find(',', pos);
            if (comma == std::string::npos) comma = header.size();
            std::string item = Trim(header.substr(pos, comma - pos));
            pos = comma + 1;
            if (item.empty()) continue;

            size_t eq = item.find('=');
            if (eq == std::string::npos) return false;
            std::string key = Trim(item.substr(0, eq));
            std::string val = Trim(item.substr(eq + 1));
            if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                val = val.substr(1, val.size() - 2);
            }

            if (key == "username") {
                if (val != username) return false;
                got_user = val;
            } else if (key == "realm") {
                if (realm && val != realm) return false;
                got_realm = val;
            } else if (key == "nonce") {
                got_nonce = val;
            } else if (key == "uri") {
                got_uri = val;
            } else if (key == "response") {
                got_response = val;
            } else if (key == "qop") {
                got_qop = val;
            } else if (key == "nc") {
                got_nc = val;
            } else if (key == "cnonce") {
                got_cnonce = val;
            }
            // opaque 等其余字段忽略
        }

        if (got_user.empty() || got_uri.empty() || got_response.empty()) return false;

        std::string ha1 = password_is_hash
                            ? std::string(password)
                            : Md5(got_user + ":" + got_realm + ":" + std::string(password));
        if (ha1.empty()) return false;

        std::string ha2 = std::string(method) + ":" + got_uri;
        std::string ha2_hash = Md5(ha2);
        if (ha2_hash.empty()) return false;

        std::string expect;
        if (!got_qop.empty()) {
            expect = Md5(ha1 + ":" + got_nonce + ":" + got_nc + ":" + got_cnonce + ":" +
                        got_qop + ":" + ha2_hash);
        } else {
            expect = Md5(ha1 + ":" + got_nonce + ":" + ha2_hash);
        }
        if (expect.empty() || expect.size() != got_response.size()) return false;

        uint8_t diff = 0;
        for (size_t i = 0; i < expect.size(); ++i) {
            diff |= static_cast<uint8_t>(expect[i] ^ got_response[i]);
        }
        return diff == 0;
    }

    /// @brief 生成一个Digest认证的挑战
    std::string RequestDigestChallenge(const char* realm) 
    {
        const char* r = (realm && *realm) ? realm : "asyncesp";
        return std::string(R"(realm=")") + r + R"(", qop="auth", nonce=")"
                + RandomHex(16) + R"(", opaque=")" + RandomHex(16) + '"';
    }

    /// @brief 摘要认证的 MD5 哈希计算
    std::string DigestHash(const char* username, const char* password, const char* realm) {
        if (!username || !password) return {};
        std::string base = std::string(username) + ":" + (realm ? realm : "") + ":" + password;
        std::string md5  = Md5(base);
        if (md5.empty()) return {};
        return std::string(username) + ":" + (realm ? realm : "") + ":" + md5;
    }

}  // namespace aw
