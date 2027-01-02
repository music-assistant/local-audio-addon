#include "web_auth.h"
#include <fstream>
#include <openssl/crypto.h>
#include <openssl/rand.h>

namespace manager {
static auto digest(std::string_view text) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> result;
    SHA256(reinterpret_cast<const unsigned char*>(text.data()), text.size(), result.data());
    return result;
}

WebAuth::WebAuth(const ConfigPaths& config)
    : prefix_("local_audio_" + std::to_string(config.port) + "=") {
    if (!config.token_required()) return;
    std::ifstream file(config.web_token_file);
    std::string token;
    if (!std::getline(file, token) || token.empty() || file.peek() != EOF || file.bad())
        throw std::runtime_error("Cannot read WEB_ADMIN_TOKEN file");
    digest_ = digest(token);
}

bool WebAuth::verify(std::string_view token) const {
    return digest_ && CRYPTO_memcmp(digest_->data(), digest(token).data(), digest_->size()) == 0;
}

std::string_view WebAuth::cookie(std::string_view cookies) const {
    while (!cookies.empty()) {
        auto end = cookies.find(';');
        auto field = cookies.substr(0, end);
        while (field.starts_with(' ') || field.starts_with('\t')) field.remove_prefix(1);
        if (field.starts_with(prefix_)) return field.substr(prefix_.size());
        if (end == cookies.npos) break;
        cookies.remove_prefix(end + 1);
    }
    return {};
}

static bool matches(std::string_view id, std::string_view candidate) {
    return id.size() == candidate.size() && CRYPTO_memcmp(id.data(), candidate.data(), id.size()) == 0;
}

bool WebAuth::session(std::string_view cookies) const {
    auto candidate = cookie(cookies);
    for (const auto& entry : sessions_)
        if (entry.expires > Clock::now() && matches(entry.id, candidate)) return true;
    return false;
}

static constexpr auto attributes = "; Path=/; HttpOnly; SameSite=Strict";

std::string WebAuth::login() {
    unsigned char bytes[32];
    if (RAND_bytes(bytes, sizeof bytes) != 1) throw std::runtime_error("Cannot issue session");
    constexpr char hex[] = "0123456789abcdef";
    std::string id;
    for (auto byte : bytes) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    if (sessions_.size() >= 64) sessions_.pop_front();
    sessions_.push_back({id, Clock::now() + std::chrono::hours(12)});
    return prefix_ + id + attributes;
}

std::string WebAuth::logout(std::string_view cookies) {
    auto candidate = cookie(cookies);
    std::erase_if(sessions_, [&](const auto& entry) { return matches(entry.id, candidate); });
    return prefix_ + "; Max-Age=0" + attributes;
}
}
