#ifndef AW_WEB_AUTHENTICATION_H_
#define AW_WEB_AUTHENTICATION_H_

#include <string>

namespace aw {

    /// @brief Basic 认证：token 为 Authorization 里 "Basic " 之后的 base64 串
    bool CheckBasic(const char* base64_token, const char* username, const char* password);

    /// @brief Digest 认证：params 为 Authorization 里 "Digest " 之后的参数串
    bool CheckDigest(const char* params, const char* method, const char* username,
                    const char* password, const char* realm, bool password_is_hash);

    /// @brief 生成 WWW-Authenticate: Digest 的挑战参数（不含 "Digest " 前缀）
    std::string RequestDigestChallenge(const char* realm);

    /// @brief 生成 "user:realm:password" 的 MD5（用于设备端只存哈希）
    std::string DigestHash(const char* username, const char* password, const char* realm);

}  // namespace aw

#endif  // AW_WEB_AUTHENTICATION_H_
