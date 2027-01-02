#include "control_socket.h"
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <charconv>
#include <sstream>

namespace manager {
namespace asio = boost::asio;
using asio::use_awaitable;
using Socket = asio::local::stream_protocol::socket;

asio::awaitable<std::string> ControlSocket::send_command(
    std::filesystem::path path, std::string command, Timeout timeout) {
    if (command.empty() || command.find_first_of("\r\n\0", 0, 3) != command.npos)
        throw ControlError(ControlError::protocol, "Expected one command");
    auto executor = co_await asio::this_coro::executor;
    auto socket = std::make_shared<Socket>(executor);
    asio::steady_timer deadline(executor, timeout);
    deadline.async_wait([socket](boost::system::error_code ec) {
        if (!ec) socket->close(ec);
    });
    std::string reply;
    try {
        Socket::endpoint_type endpoint(path.string());
        co_await socket->async_connect(endpoint, use_awaitable);
        command += '\n';
        co_await asio::async_write(*socket, asio::buffer(command), use_awaitable);
        boost::system::error_code ec;
        co_await asio::async_read(*socket, asio::dynamic_buffer(reply, 256 * 1024),
                                  asio::redirect_error(use_awaitable, ec));
        if (ec && ec != asio::error::eof) throw boost::system::system_error(ec);
        if (!ec) throw ControlError(ControlError::protocol, "Oversized control reply");
    } catch (const boost::system::system_error& e) {
        if (deadline.expiry() <= std::chrono::steady_clock::now())
            throw ControlError(ControlError::timeout, "Control socket timeout");
        throw ControlError(ControlError::transport, e.what());
    }
    if (reply == "ok") co_return "";
    if (reply.starts_with("ok\n")) co_return reply.substr(3);
    if (reply.starts_with("error")) throw ControlError(ControlError::rejected, reply);
    throw ControlError(ControlError::protocol, "Invalid control reply");
}

static PlayerStatusKv parse_status(std::string payload) {
    std::istringstream lines(std::move(payload));
    PlayerStatusKv s;
    for (std::string line; std::getline(lines, line);) {
        auto eq = line.find('=');
        if (eq == line.npos || !eq) continue;
        auto key = line.substr(0, eq);
        if (key == "pairing_code") {
            auto pin = line.substr(eq + 1);
            if (pin.size() == 6 && pin.find_first_not_of("0123456789") == pin.npos)
                s.pending_pin = pin;
            continue;
        }
        auto lower = key;
        for (auto& c : lower) c = std::tolower(static_cast<unsigned char>(c));
        if (lower.find("token") != key.npos || lower.find("psk") != key.npos ||
            lower.find("pin") != key.npos || lower.find("pairing_code") != key.npos ||
            lower.find("password") != key.npos || lower.find("secret") != key.npos ||
            lower.find("credential") != key.npos || lower.find("url") != key.npos ||
            lower == "last_pairing_reason") continue;
        s.raw[key] = line.substr(eq + 1);
    }
    if (s.raw.empty()) throw ControlError(ControlError::protocol, "Missing status fields");
    auto text = [&](const char* key) {
        auto it = s.raw.find(key);
        return it == s.raw.end() ? std::string{} : it->second;
    };
    auto number = [&](const char* key) -> std::optional<int64_t> {
        auto value = text(key);
        int64_t n;
        auto end = value.data() + value.size();
        auto result = std::from_chars(value.data(), end, n);
        if (result.ec != std::errc{} || result.ptr != end) return {};
        return n;
    };
    s.name = text("name");
    s.client_id = text("client_id");
    s.connected = text("connected") == "1";
    s.server_name = text("server_name");
    s.server_id = text("server_id");
    s.trust = text("trust");
    s.paired_servers = number("paired_servers");
    s.state = text("state");
    s.streaming = text("streaming") == "1";
    s.codec = text("codec");
    s.sample_rate = number("sample_rate");
    s.channels = number("channels");
    s.bit_depth = number("bit_depth");
    s.title = text("title");
    s.artist = text("artist");
    s.album = text("album");
    s.position_ms = number("position_ms");
    s.duration_ms = number("duration_ms");
    s.player_volume = number("player_volume");
    s.player_muted = text("player_muted") == "1";
    s.output_delay_ms = number("output_delay_ms");
    s.output = text("output");
    s.input = text("input");
    s.input_streaming = text("input_streaming") == "1";
    return s;
}

asio::awaitable<PlayerStatusKv> ControlSocket::query_status_kv(
    std::filesystem::path path, Timeout timeout) {
    co_return parse_status(co_await send_command(path, "status-kv", timeout));
}

asio::awaitable<void> ControlSocket::watch(
    std::filesystem::path path, std::function<void(PlayerStatusKv)> update, Timeout timeout) {
    auto executor = co_await asio::this_coro::executor;
    auto socket = std::make_shared<Socket>(executor);
    asio::steady_timer deadline(executor, timeout);
    deadline.async_wait([socket](boost::system::error_code ec) {
        if (!ec) socket->close(ec);
    });
    try {
        co_await socket->async_connect(Socket::endpoint_type(path.string()), use_awaitable);
        co_await asio::async_write(*socket, asio::buffer("watch\n", 6), use_awaitable);
        std::string buffer;
        constexpr size_t limit = 256 * 1024;
        auto n = co_await asio::async_read_until(*socket, asio::dynamic_buffer(buffer, limit),
                                                '\n', use_awaitable);
        if (buffer.starts_with("error"))
            throw ControlError(ControlError::rejected, "Watch rejected");
        if (!buffer.starts_with("ok\n"))
            throw ControlError(ControlError::protocol, "Invalid watch reply");
        buffer.erase(0, n);
        for (;;) {
            n = co_await asio::async_read_until(*socket, asio::dynamic_buffer(buffer, limit),
                                                "\n\n", use_awaitable);
            // Only the initial snapshot has a deadline. Unchanged players can stay quiet.
            deadline.cancel();
            update(parse_status(buffer.substr(0, n)));
            buffer.erase(0, n);
        }
    } catch (const boost::system::system_error& e) {
        if (!socket->is_open()) throw ControlError(ControlError::timeout, "Watch timeout");
        throw ControlError(ControlError::transport, e.what());
    }
}

nlohmann::json PlayerStatusKv::json() const {
    auto nullable = [](auto n) { return n ? nlohmann::json(*n) : nlohmann::json(nullptr); };
    return {{"raw", raw}, {"name", name}, {"client_id", client_id}, {"connected", connected},
            {"server_name", server_name}, {"server_id", server_id}, {"trust", trust},
            {"paired_servers", nullable(paired_servers)},
            {"state", state}, {"streaming", streaming}, {"codec", codec},
            {"sample_rate", nullable(sample_rate)}, {"channels", nullable(channels)},
            {"bit_depth", nullable(bit_depth)}, {"title", title}, {"artist", artist},
            {"album", album}, {"position_ms", nullable(position_ms)},
            {"duration_ms", nullable(duration_ms)}, {"player_volume", nullable(player_volume)},
            {"player_muted", player_muted}, {"output_delay_ms", nullable(output_delay_ms)},
            {"output", output}, {"input", input}, {"input_streaming", input_streaming}};
}
}
