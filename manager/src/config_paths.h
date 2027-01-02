#pragma once
#include "process_supervisor.h"
#include <cstdint>
#include <filesystem>
#include <string>

namespace manager {
struct ConfigPaths {
    std::string host = "127.0.0.1";
    uint16_t port = 8096;
    std::filesystem::path data = "/data", run = "/run/sendspin-cli";
    std::filesystem::path default_pa = "/etc/pulse/default.pa";
    bool ingress_only = false, optional_http = false, mock_hardware = false;
    bool allow_local_admin = false;
    std::filesystem::path web_token_file{};
    bool token_required() const { return !ingress_only && !web_token_file.empty(); }
    bool writable() const { return ingress_only || allow_local_admin || token_required(); }
    std::filesystem::path basic_conf{};
    ManagedProcessSpec basic{};

    std::filesystem::path config() const { return data / "advanced/config.yaml"; }
    std::filesystem::path state() const { return data / "state"; }
    static ConfigPaths parse(int argc, char** argv);
};
}
