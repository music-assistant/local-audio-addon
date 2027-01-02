#pragma once
#include "audio_api.h"
#include "advanced.h"
#include "config_paths.h"
#include "log_store.h"
#include "mqtt_bridge.h"
#include "web_auth.h"
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/thread_pool.hpp>
#include <optional>

namespace manager {
class Stream;
struct IngressGuard {
    static bool allows(const boost::asio::ip::address& peer);
};

class HttpServer {
public:
    HttpServer(boost::asio::io_context& io, ConfigPaths config, std::shared_ptr<LogStore> logs,
               std::shared_ptr<ProcessSupervisor> supervisor = {});
    ~HttpServer();
    void shutdown() { mqtt_.stop(); advanced_.shutdown_triggers(); }
    uint16_t port() const { return acceptor_.local_endpoint().port(); }
    bool basic_mode() const { return advanced_.mode() == "basic"; }
    nlohmann::json status(bool authenticated = false) const;
    nlohmann::json players() const { return advanced_.players(); }
    void on_trigger(TriggerEvents::Callback callback) { advanced_.on_trigger(std::move(callback)); }

private:
    boost::asio::awaitable<void> serve(boost::asio::ip::tcp::socket socket);
    boost::asio::awaitable<AudioResponse> audio_request(std::string_view method,
                                                       std::string path, std::string_view body);
    void accept();
    ConfigPaths config_;
    WebAuth auth_;
    std::shared_ptr<LogStore> logs_;
    std::shared_ptr<ProcessSupervisor> supervisor_;
    boost::asio::ip::tcp::acceptor acceptor_;
    using Viewers = std::vector<std::weak_ptr<Stream>>;
    std::shared_ptr<Viewers> viewers_ = std::make_shared<Viewers>();
    boost::asio::thread_pool audio_worker_{1};
    std::optional<AudioApi> audio_;
    Advanced advanced_;
    MqttBridge mqtt_;
    std::deque<std::pair<std::string, std::string>> exports_;
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};
}
