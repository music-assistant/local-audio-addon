#include "http_server.h"
#include <boost/asio/signal_set.hpp>
#include <iostream>

int main(int argc, char** argv) try {
    auto config = manager::ConfigPaths::parse(argc, argv);
    boost::asio::io_context io(1);
    boost::asio::signal_set signals(io, SIGTERM, SIGINT);
    signals.async_wait([&](auto, int) { io.stop(); });
    auto logs = std::make_shared<manager::LogStore>();
    manager::HttpServer server(io, config, logs);
    logs->append({{}, "info", "startup", "manager", "Listening on " + config.host + ":" +
                  std::to_string(server.port())});
    io.run();
    return 0;
} catch (const std::exception& error) {
    std::cerr << "local-audio-manager: " << error.what() << '\n';
    return 1;
}
