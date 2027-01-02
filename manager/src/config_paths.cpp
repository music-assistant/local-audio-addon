#include "config_paths.h"
#include <charconv>
#include <cstdlib>
#include <stdexcept>

namespace manager {
template<class T>
static T parse_number(std::string_view text) {
    T value{};
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("Invalid numeric option");
    return value;
}

static uint16_t parse_port(std::string_view text) {
    auto port = parse_number<uint16_t>(text);
    if (!port) throw std::invalid_argument("Expected port 1-65535");
    return port;
}

ConfigPaths ConfigPaths::parse(int argc, char** argv) {
    ConfigPaths config;
    auto& basic = config.basic;
    basic.id = basic.name = "basic";
    bool explicit_port = false;
    if (auto path = std::getenv("DEFAULT_PA_PATH"); path && *path) config.default_pa = path;
    if (auto value = std::getenv("MOCK_HARDWARE")) {
        std::string_view flag(value);
        if (flag == "true" || flag == "1") config.mock_hardware = true;
        else if (flag != "false" && flag != "0")
            throw std::invalid_argument("Expected boolean MOCK_HARDWARE");
    }
    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--ingress-only") config.ingress_only = true;
        else if (arg == "--allow-local-admin") config.allow_local_admin = true;
        else if (arg == "--optional-http") config.optional_http = true;
        else if (arg == "--mock-hardware") config.mock_hardware = true;
        else if (++i == argc) throw std::invalid_argument("Missing value: " + arg);
        else if (arg == "--listen-host") config.host = argv[i];
        else if (arg == "--web-token-file") {
            if (!*argv[i]) throw std::invalid_argument("Missing web token file");
            config.web_token_file = argv[i];
        }
        else if (arg == "--listen-port") {
            config.port = parse_port(argv[i]);
            explicit_port = true;
        }
        else if (arg == "--data-dir") config.data = argv[i];
        else if (arg == "--default-pa-path") config.default_pa = argv[i];
        else if (arg == "--run-dir") config.run = argv[i];
        else if (arg == "--basic-player-bin") basic.executable = argv[i];
        else if (arg == "--basic-conf") config.basic_conf = argv[i];
        else if (arg == "--basic-port") basic.port = parse_port(argv[i]);
        else if (arg == "--basic-state-dir") basic.state_dir = argv[i];
        else if (arg == "--basic-control-socket") basic.control_socket = argv[i];
        else if (arg == "--basic-uid") basic.uid = parse_number<uid_t>(argv[i]);
        else if (arg == "--basic-gid") basic.gid = parse_number<gid_t>(argv[i]);
        else if (arg == "--basic-home") basic.home = argv[i];
        else if (arg == "--basic-groups") {
            std::string_view groups(argv[i]);
            while (!groups.empty()) {
                auto comma = groups.find(',');
                basic.supplementary_groups.push_back(parse_number<gid_t>(groups.substr(0, comma)));
                if (comma == groups.npos) break;
                groups.remove_prefix(comma + 1);
            }
        }
        else throw std::invalid_argument("Unknown flag: " + arg);
    }
    if (auto port = std::getenv("WEB_PORT"); port && !explicit_port) config.port = parse_port(port);
    if (!config.ingress_only && config.allow_local_admin && !config.token_required() &&
        config.host != "127.0.0.1" && config.host != "::1")
        throw std::invalid_argument("WEB_ALLOW_LOCAL_ADMIN requires loopback WEB_HOST or WEB_ADMIN_TOKEN");
    if (basic.uid.has_value() != basic.gid.has_value())
        throw std::invalid_argument("Specify both --basic-uid and --basic-gid");
    if (basic.state_dir.empty()) basic.state_dir = config.state();
    if (basic.control_socket.empty()) basic.control_socket = config.run / "socket/control.sock";
    basic.args = {"--config", config.basic_conf, "--state-dir", basic.state_dir,
                  "--control-socket", basic.control_socket};
    return config;
}
}
