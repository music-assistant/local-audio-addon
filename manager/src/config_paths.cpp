#include "config_paths.h"
#include <charconv>
#include <cstdlib>
#include <stdexcept>

namespace manager {
static uint16_t parse_port(std::string_view text) {
    uint16_t port{};
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, port);
    if (result.ec != std::errc{} || result.ptr != end || !port)
        throw std::invalid_argument("Expected port 1-65535");
    return port;
}

ConfigPaths ConfigPaths::parse(int argc, char** argv) {
    ConfigPaths config;
    if (auto port = std::getenv("WEB_PORT")) config.port = parse_port(port);
    if (auto value = std::getenv("MOCK_HARDWARE")) {
        std::string_view flag(value);
        if (flag == "true" || flag == "1") config.mock_hardware = true;
        else if (flag != "false" && flag != "0")
            throw std::invalid_argument("Expected boolean MOCK_HARDWARE");
    }
    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--ingress-only") config.ingress_only = true;
        else if (arg == "--mock-hardware") config.mock_hardware = true;
        else if (++i == argc) throw std::invalid_argument("Missing value: " + arg);
        else if (arg == "--listen-host") config.host = argv[i];
        else if (arg == "--listen-port") config.port = parse_port(argv[i]);
        else if (arg == "--data-dir") config.data = argv[i];
        else if (arg == "--run-dir") config.run = argv[i];
        else throw std::invalid_argument("Unknown flag: " + arg);
    }
    return config;
}
}
