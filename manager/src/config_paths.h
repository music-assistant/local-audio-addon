#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace manager {
struct ConfigPaths {
    std::string host = "127.0.0.1";
    uint16_t port = 8099;
    std::filesystem::path data = "/data", run = "/run/sendspin-cli";
    bool ingress_only = false, mock_hardware = false;

    std::filesystem::path config() const { return data / "advanced/config.yaml"; }
    std::filesystem::path state() const { return data / "state"; }
    static ConfigPaths parse(int argc, char** argv);
};
}
