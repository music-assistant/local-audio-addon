#pragma once
#include "config_paths.h"
#include "log_store.h"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/awaitable.hpp>

namespace manager {
struct IngressGuard {
    static bool allows(const boost::asio::ip::address& peer);
};

class HttpServer {
public:
    HttpServer(boost::asio::io_context& io, ConfigPaths config, std::shared_ptr<LogStore> logs,
               std::shared_ptr<ProcessSupervisor> supervisor = {});
    uint16_t port() const { return acceptor_.local_endpoint().port(); }
    nlohmann::json status() const;

private:
    boost::asio::awaitable<void> serve(boost::asio::ip::tcp::socket socket);
    void accept();
    ConfigPaths config_;
    std::shared_ptr<LogStore> logs_;
    std::shared_ptr<ProcessSupervisor> supervisor_;
    boost::asio::ip::tcp::acceptor acceptor_;
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};
}
