#include "http_server.h"
#include <boost/asio/signal_set.hpp>
#include <iostream>

int main(int argc, char** argv) try {
    auto config = manager::ConfigPaths::parse(argc, argv);
    boost::asio::io_context io(1);
    boost::asio::signal_set signals(io, SIGTERM, SIGINT);
    auto logs = std::make_shared<manager::LogStore>();
    int result = 0;
    auto supervisor = std::make_shared<manager::ProcessSupervisor>(io, logs, [&](int code) {
        result = code;
        io.stop();
    });
    signals.async_wait([&](auto, int) { supervisor->stop_all(); });
    std::optional<manager::HttpServer> server;
    try {
        server.emplace(io, config, logs, supervisor);
        logs->append({{}, "info", "startup", "manager", "Listening on " + config.host + ":" +
                      std::to_string(server->port())});
    } catch (const boost::system::system_error& error) {
        if (!config.optional_http || config.ingress_only) throw;
        auto warning = "Cannot listen on " + config.host + ":" + std::to_string(config.port) +
                       " (" + error.code().message() + "); continuing playback without HTTP";
        std::cerr << "local-audio-manager: warning: " << warning << '\n';
        logs->append({{}, "warn", "startup", "manager", warning});
    }
    if (!config.basic_conf.empty())
        supervisor->start(std::move(config.basic));
    io.run();
    return result;
} catch (const std::exception& error) {
    std::cerr << "local-audio-manager: " << error.what() << '\n';
    return 1;
}
