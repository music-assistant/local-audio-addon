#pragma once
#include <boost/asio/local/datagram_protocol.hpp>
#include <filesystem>
#include <functional>
#include <optional>

namespace manager {
class TriggerEvents : public std::enable_shared_from_this<TriggerEvents> {
public:
    using Callback = std::function<void(std::string, bool)>;
    TriggerEvents(boost::asio::io_context&, std::filesystem::path, std::optional<uid_t>, Callback);
    ~TriggerEvents();
    void listen();
    void close();
    static void send(const std::filesystem::path&, std::string id, std::string event);
private:
    boost::asio::local::datagram_protocol::socket socket_;
    std::filesystem::path path_;
    Callback callback_;
    std::array<char, 64> buffer_;
};
}
