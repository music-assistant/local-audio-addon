#include "settings.h"
#include "atomic_yaml.h"

namespace manager {
namespace fs = std::filesystem;
using nlohmann::json;

static bool in_range(const json& value, int low, int high) {
    return value.is_number_integer() && value.get<double>() >= low && value.get<double>() <= high;
}

std::optional<int> read_buffer_ms(const YAML::Node& config) {
    auto value = config["buffer_ms"];
    if (!value) {
        // Only the first two whole-second values from the old UI fit the CLI range.
        int seconds = config["buffer_seconds"].as<int>(0);
        if (seconds == 1 || seconds == 2) return seconds * 1000;
        return {};
    }
    if (value.IsNull()) return {};
    int ms = value.as<int>();
    if (ms < 10 || ms > 2000) throw std::runtime_error("Invalid buffer_ms: expected 10 to 2000");
    return ms;
}

static bool valid(const json& values, bool mqtt) {
    if (!mqtt)
        return in_range(values.at("base_player_port"), 1024, 65535) &&
               in_range(values.at("base_source_port"), 1024, 65535) &&
               values.at("base_player_port") != values.at("base_source_port");
    auto& host = values.at("host").get_ref<const std::string&>();
    if (!in_range(values.at("port"), 1, 65535) || (values.at("enabled") && host.empty()) ||
        host.find_first_of(" \t/@?#") != host.npos) return false;
    for (auto key : {"discovery_prefix", "base_topic"}) {
        auto& topic = values.at(key).get_ref<const std::string&>();
        if (topic.empty() || topic.find_first_of("+#") != topic.npos) return false;
    }
    return true;
}

boost::asio::awaitable<AudioResponse> settings_request(fs::path config, std::string path,
                                                       std::optional<json> update) try {
    bool mqtt = path != "/api/settings";
    if (mqtt) config.replace_filename("mqtt.yaml");
    if (fs::is_symlink(config.parent_path()) || fs::is_symlink(config))
        co_return AudioResponse{503};
    bool exists = fs::exists(config);
    YAML::Node node = exists ? YAML::LoadFile(config) : YAML::Node();
    if (!node.IsNull() && !node.IsMap()) co_return AudioResponse{503};
    if (!exists && !mqtt) node["advanced_mode"] = false;

    json values = {{"reset_sinks", true},
                   {"base_player_port", 8928}, {"base_source_port", 8950}};
    if (mqtt) values = {{"enabled", false}, {"host", ""}, {"port", 1883}, {"username", ""},
                        {"password", ""}, {"use_tls", false}, {"discovery_prefix", "homeassistant"},
                        {"base_topic", "local_audio"}};
    for (auto& [key, value] : values.items()) {
        auto saved = node[key];
        if (!saved || saved.IsNull()) continue;
        if (mqtt && key != "password" && saved.is(node["password"])) co_return AudioResponse{503};
        if (value.is_boolean()) value = saved.as<bool>();
        else if (value.is_number()) value = saved.as<int>();
        else value = saved.as<std::string>();
    }
    if (!mqtt) {
        auto ms = read_buffer_ms(node);
        values["buffer_ms"] = ms ? json(*ms) : json(nullptr);
    }
    if (update) {
        if (mqtt) update->erase("password_set");
        if (update->empty()) co_return AudioResponse{400};
        for (auto& [key, value] : update->items()) {
            if (!values.contains(key)) co_return AudioResponse{400};
            auto& old = values.at(key);
            if (key == "buffer_ms") {
                if (!value.is_null() && !in_range(value, 10, 2000)) co_return AudioResponse{400};
                node.remove("buffer_seconds");
                if (value.is_null()) node.remove(key);
                else node[key] = value.get<int>();
            } else if (old.is_string()) {
                if (!value.is_string()) co_return AudioResponse{400};
                auto& text = value.get_ref<const std::string&>();
                if (text.size() > 1024 || text.find_first_of("\r\n\0", 0, 3) != text.npos)
                    co_return AudioResponse{400};
                if (key == "password" && text == "********") continue;
                node[key] = text;
            } else if (old.is_boolean() && value.is_boolean()) node[key] = value.get<bool>();
            else if (old.is_number() && in_range(value, 1, 65535)) node[key] = value.get<int>();
            else co_return AudioResponse{400};
            old = value;
        }
        if (!valid(values, mqtt)) co_return AudioResponse{400};
        AtomicYaml::write(config, node, mqtt);
    }
    if (path == "/api/mqtt/status") {
        std::string status = values.at("enabled") ? "configured-pending" : "disabled";
        co_return AudioResponse{200, {{"status", status}}};
    }
    if (mqtt) {
        values["password_set"] = values.at("password") != "";
        values.erase("password");
    }
    co_return AudioResponse{200, std::move(values), true};
} catch (const std::exception&) {
    co_return AudioResponse{503, {{"error", "Cannot read or save configuration"}}};
}
}
