#pragma once
#include <boost/asio/awaitable.hpp>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>

namespace manager {
struct PlayerStatusKv {
    std::string name, client_id, server_name, server_id, trust, state,
                codec, title, artist, album, output, input;
    bool connected{}, streaming{}, player_muted{}, input_streaming{};
    std::optional<int64_t> paired_servers, sample_rate, channels, bit_depth, position_ms,
                           duration_ms, player_volume, output_delay_ms;
    std::map<std::string, std::string> raw;
    std::string pending_pin; // Private; never serialized by json().
    nlohmann::json json() const;
};

struct ControlError : std::runtime_error {
    enum Kind { transport, timeout, rejected, protocol } kind;
    ControlError(Kind kind, const std::string& message) : runtime_error(message), kind(kind) {}
};

struct ControlSocket {
    using Timeout = std::chrono::milliseconds;
    static boost::asio::awaitable<std::string> send_command(
        std::filesystem::path path, std::string command, Timeout timeout = Timeout(2000));
    static boost::asio::awaitable<PlayerStatusKv> query_status_kv(
        std::filesystem::path path, Timeout timeout = Timeout(2000));
    static boost::asio::awaitable<void> watch(
        std::filesystem::path path, std::function<void(PlayerStatusKv)> update,
        Timeout timeout = Timeout(2000));
};
}
