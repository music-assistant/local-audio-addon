#pragma once
#include "config_paths.h"
#include <array>
#include <chrono>
#include <deque>
#include <optional>
#include <openssl/sha.h>

namespace manager {
class WebAuth {
public:
    explicit WebAuth(const ConfigPaths& config);
    bool verify(std::string_view token) const;
    bool session(std::string_view cookies) const;
    std::string login();
    std::string logout(std::string_view cookies);

private:
    using Clock = std::chrono::steady_clock;
    struct Session {
        std::string id;
        Clock::time_point expires;
    };
    std::optional<std::array<unsigned char, SHA256_DIGEST_LENGTH>> digest_;
    std::deque<Session> sessions_;
    std::string prefix_;
    std::string_view cookie(std::string_view cookies) const;
};
}
