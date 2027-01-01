#include "http_server.h"
#include "atomic_yaml.h"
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
    manager::HttpServer server(io, config, logs, supervisor);
    if (!config.basic_conf.empty() && !manager::AtomicYaml::advanced(config.config()))
        supervisor->start(std::move(config.basic));
    logs->append({{}, "info", "startup", "manager", "Listening on " + config.host + ":" +
                  std::to_string(server.port())});
    io.run();
    return result;
} catch (const std::exception& error) {
    std::cerr << "local-audio-manager: " << error.what() << '\n';
    return 1;
}
