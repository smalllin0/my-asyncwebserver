#include "aw/Url.h"

#include <cctype>
#include <string_view>
#include <utility>

namespace aw {
namespace {

std::string ToLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool ParsePort(std::string_view text, uint16_t& port) {
    if (text.empty()) return false;
    unsigned long value = 0;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        value = value * 10 + static_cast<unsigned long>(c - '0');
        if (value > 65535) return false;
    }
    if (value == 0) return false;
    port = static_cast<uint16_t>(value);
    return true;
}

}  // namespace

bool ParseUrl(std::string_view url, Url& out, bool allow_websocket) {
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos || scheme_end == 0) return false;

    const std::string scheme = ToLower(url.substr(0, scheme_end));
    Url parsed;
    if (scheme == "http") {
        parsed.scheme = Url::Scheme::kHttp;
        parsed.port   = 80;
    } else if (scheme == "https") {
        parsed.scheme = Url::Scheme::kHttps;
        parsed.port   = 443;
        parsed.tls    = true;
    } else if (allow_websocket && scheme == "ws") {
        parsed.scheme = Url::Scheme::kWs;
        parsed.port   = 80;
    } else if (allow_websocket && scheme == "wss") {
        parsed.scheme = Url::Scheme::kWss;
        parsed.port   = 443;
        parsed.tls    = true;
    } else {
        return false;
    }

    const size_t authority_begin = scheme_end + 3;
    if (authority_begin >= url.size()) return false;

    size_t authority_end = authority_begin;
    while (authority_end < url.size() &&
           url[authority_end] != '/' && url[authority_end] != '?' && url[authority_end] != '#') {
        ++authority_end;
    }

    std::string_view authority = url.substr(authority_begin, authority_end - authority_begin);
    if (authority.empty()) return false;
    if (const size_t at = authority.rfind('@'); at != std::string::npos) {
        authority.remove_prefix(at + 1);
    }
    if (authority.empty()) return false;

    std::string_view host_part;
    std::string_view port_text;
    bool explicit_port = false;

    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) return false;
        host_part = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return false;
            port_text    = authority.substr(close + 2);
            explicit_port = true;
        }
        parsed.host_header.reserve(host_part.size() + 12);
        parsed.host_header.push_back('[');
        parsed.host_header.append(host_part);
        parsed.host_header.push_back(']');
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            host_part    = authority.substr(0, colon);
            port_text    = authority.substr(colon + 1);
            explicit_port = true;
        } else {
            host_part = authority;
        }
        if (host_part.empty()) return false;
        parsed.host_header.assign(host_part);
    }

    if (host_part.empty()) return false;
    parsed.host.assign(host_part);
    if (explicit_port) {
        if (!ParsePort(port_text, parsed.port)) return false;
        parsed.host_header.push_back(':');
        parsed.host_header.append(std::to_string(parsed.port));
    }

    std::string_view rest = url.substr(authority_end);
    if (const size_t hash = rest.find('#'); hash != std::string_view::npos) {
        rest = rest.substr(0, hash);
    }
    if (rest.empty()) {
        parsed.path = "/";
    } else if (rest.front() == '/') {
        parsed.path.assign(rest);
    } else if (rest.front() == '?') {
        parsed.path.reserve(rest.size() + 1);
        parsed.path.push_back('/');
        parsed.path.append(rest);
    } else {
        return false;
    }

    out = std::move(parsed);
    return true;
}

}  // namespace aw
