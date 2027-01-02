#include "diagnostics.h"
#include <fstream>
#include <pulse/version.h>
#include <regex>
#include <sys/utsname.h>
#include <yaml-cpp/yaml.h>

namespace manager {
using nlohmann::json;
namespace fs = std::filesystem;

static std::string redact(const std::string& text) {
    // Drop the whole field for credentials: values can contain spaces or escaped delimiters.
    static const std::regex secret(
        R"(passw(or)?d|token|psk|secret|authorization|private.key|noise.key|pairing|(^|[^a-z])(pin|code)([^a-z]|$)|@)",
        std::regex::icase);
    static const std::regex ip(R"(([0-9]{1,3}\.){3}[0-9]{1,3})");
    if (std::regex_search(text, secret)) return "[redacted]";
    return std::regex_replace(text, ip, "[IPv4]");
}

boost::asio::awaitable<std::string> download_logs(std::shared_ptr<LogStore> logs) {
    std::string result;
    for (const auto& line : logs->recent())
        result += redact(line.timestamp) + " [" + redact(line.level) + "] " +
            redact(line.category) + "/" + redact(line.source) + ": " + redact(line.message) + "\n";
    co_return result;
}

static void redact_values(json& value) {
    if (value.is_string()) value = redact(value.get_ref<const std::string&>());
    else if (value.is_structured())
        for (auto& child : value) redact_values(child);
}

static json configs(const fs::path& dir) {
    json result = json::object();
    if (fs::is_symlink(dir)) return result;
    // Project known scalar settings only. Never walk data/, follow links or dump raw YAML.
    for (auto file : {"config.yaml", "mqtt.yaml", "players.yaml", "line-ins.yaml"}) {
        auto path = dir / file;
        if (!fs::is_regular_file(fs::symlink_status(path)) || fs::hard_link_count(path) != 1) continue;
        try {
            const auto root = YAML::LoadFile(path);
            auto project = [](const YAML::Node& node) {
                json fields = json::object();
                if (node.IsMap())
                    for (auto key : {"advanced_mode", "base_player_port", "base_source_port",
                                     "buffer_ms", "reset_sinks", "enabled", "host", "port",
                                     "use_tls", "discovery_prefix", "base_topic", "name", "id",
                                     "device", "format", "source", "auto_resume"}) {
                        auto value = node[key];
                        if (!value || !value.IsScalar()) continue;
                        // An allowlisted key may be a YAML alias of a credential.
                        bool shared = false;
                        for (auto field : node)
                            if (field.first.Scalar() != key && field.second.is(value)) shared = true;
                        if (!shared) fields[key] = value.Scalar();
                    }
                return fields;
            };
            if (root.IsSequence()) {
                result[file] = json::array();
                for (auto item : root) result[file].push_back(project(item));
            } else result[file] = project(root);
        } catch (const YAML::Exception&) {
            result[file] = "unavailable";
        }
    }
    return result;
}

static json versions() {
    json result = {{"manager", MANAGER_VERSION}, {"compiler", __VERSION__},
                   {"sendspin_cli", "unknown"}, {"libpulse", pa_get_library_version()}};
    std::ifstream info("/usr/share/sendspin-cli/BUILD-INFO.txt");
    for (std::string line; std::getline(info, line);) {
        auto key = line.substr(0, line.find('='));
        if (key.size() < line.size() &&
            (key == "SENDSPIN_CLI_REF" || key == "SENDSPIN_CLI_SHA" || key == "SENDSPIN_GIT_TAG"))
            result[key == "SENDSPIN_CLI_REF" ? "sendspin_cli" : key] = line.substr(key.size() + 1);
    }
    return result;
}

boost::asio::awaitable<std::string> Diagnostics::collect(size_t phase, const ConfigPaths& paths,
                                                       std::optional<AudioApi>& api) {
    try {
        switch (phase) {
        case 1: bundle["versions"] = versions(); break;
        case 2: bundle["uptime_seconds"] = uptime; break;
        case 3: {
            utsname host{};
            uname(&host);
            bundle["host"] = {{"os", host.sysname}, {"kernel", host.release}, {"arch", host.machine}};
            break;
        }
        case 4:
            audio = api.value().snapshot();
            bundle["pulse"] = {{"available", audio.available}, {"sources", audio.sources.size()},
                               {"sinks", audio.sinks.size()}, {"cards", audio.cards.size()}};
            break;
        case 5: {
            auto& usb = bundle["usb"] = json::array();
            for (auto& card : audio.cards)
                if (identify(card.properties, card.name).bus_type == "usb") usb.push_back(card.name);
            break;
        }
        case 6:
            bundle["environment"] = {{"ingress_only", paths.ingress_only},
                                     {"mock_hardware", paths.mock_hardware},
                                     {"supervised", std::getenv("SUPERVISOR_TOKEN") != nullptr}};
            for (auto key : {"HASSIO_OS_VERSION", "SUPERVISOR_ARCH", "HAOS_VERSION", "BUILD_VERSION"})
                if (auto value = std::getenv(key)) bundle["environment"][key] = value;
            break;
        case 7: {
            auto& stats = bundle["players"] = json::array();
            for (auto& p : players) {
                json item = json::object();
                for (auto key : {"id", "name", "state", "running", "connected", "streaming",
                                 "codec", "sample_rate", "bit_depth", "channels", "buffer_ms", "output_delay_ms",
                                 "client_id", "server_id", "trust", "paired_servers", "port", "device"})
                    if (p.contains(key) && p[key].is_primitive()) item[key] = p[key];
                stats.push_back(std::move(item));
            }
            break;
        }
        case 8: {
            auto& cards = bundle["cards"] = json::array();
            auto& devices = bundle["devices"] = json::array();
            auto& sinks = bundle["sinks"] = json::array();
            for (auto& card : audio.cards)
                cards.push_back({{"name", card.name}, {"profile", card.active_profile}});
            for (auto& sink : audio.sinks) {
                auto id = sink_id(audio, sink);
                devices.push_back({{"key", id.key}, {"bus_type", id.bus_type}, {"name", sink.description}});
                sinks.push_back({{"name", sink.name}, {"state", sink.state}, {"rate", sink.rate},
                                 {"volume", sink.volume}, {"muted", sink.muted}});
            }
            break;
        }
        case 9: {
            auto& summary = bundle["triggers"];
            summary = {{"enabled", triggers.at("enabled")}, {"boards", json::array()}};
            for (const auto& board : triggers.at("boards"))
                summary["boards"].push_back({{"type", board.at("type")}, {"connected", board.at("connected")},
                                             {"channel_count", board.at("channel_count")}});
            break;
        }
        case 10: bundle["configs"] = configs(paths.config().parent_path()); break;
        }
    } catch (const std::exception&) {
        bundle["unavailable"].push_back(phases[phase - 1]);
    }
    if (phase != phases.size()) co_return std::string{};
    redact_values(bundle);
    co_return bundle.dump(2, ' ', false, json::error_handler_t::replace);
}
}
