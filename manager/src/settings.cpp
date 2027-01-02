#include "settings.h"
#include "atomic_yaml.h"
#include "log_store.h"
#include <fstream>
#include <iostream>

namespace manager {
namespace fs = std::filesystem;
using nlohmann::json;

struct SettingsError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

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
    if (ms < 10 || ms > 2000) throw SettingsError("Invalid buffer_ms: expected 10 to 2000");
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

static AudioResponse settings_failure(LogStore& logs, const fs::path& file, bool update,
                                      const std::string& reason) {
    auto message = std::string(update ? "Cannot update " : "Cannot load ") +
                   file.filename().string() + ": " + reason;
    try {
        logs.append({{}, "error", "config", "manager", message});
    } catch (const std::exception&) {
        // The same full disk may also prevent the log store from persisting the entry.
        std::cerr << message << '\n';
    }
    return {503, {{"error", "Cannot read or save configuration"}}};
}

boost::asio::awaitable<AudioResponse> settings_request(LogStore& logs, fs::path config,
                                                       std::string path, std::optional<json> update) try {
    bool mqtt = path != "/api/settings";
    if (mqtt) config.replace_filename("mqtt.yaml");
    if (fs::is_symlink(config.parent_path()) || fs::is_symlink(config))
        throw SettingsError("Refusing a symbolic link");
    bool exists = fs::exists(config);
    YAML::Node node;
    if (exists) {
        if (!fs::is_regular_file(config)) throw SettingsError("Not a regular file");
        std::ifstream input(config);
        if (!input) throw std::system_error(errno, std::generic_category());
        node = YAML::Load(input);
        if (input.bad()) throw std::system_error(errno, std::generic_category());
    }
    if (!node.IsNull() && !node.IsMap()) throw SettingsError("Expected a YAML mapping");
    if (!exists && !mqtt) node["advanced_mode"] = false;

    json values = {{"reset_sinks", true},
                   {"base_player_port", 8928}, {"base_source_port", 8950}};
    if (mqtt) values = {{"enabled", false}, {"host", ""}, {"port", 1883}, {"username", ""},
                        {"password", ""}, {"use_tls", false}, {"discovery_prefix", "homeassistant"},
                        {"base_topic", "local_audio"}};
    for (auto& [key, value] : values.items()) {
        auto saved = node[key];
        if (!saved || saved.IsNull()) continue;
        if (mqtt && key != "password" && saved.is(node["password"]))
            throw SettingsError("Credential alias in public field");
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
} catch (const YAML::Exception& error) {
    // YAML exception text can include the original scalar.
    std::string reason = "Invalid YAML";
    if (!error.mark.is_null()) reason += " at line " + std::to_string(error.mark.line + 1);
    co_return settings_failure(logs, config, update.has_value(), reason);
} catch (const std::system_error& error) {
    co_return settings_failure(logs, config, update.has_value(), error.code().message());
} catch (const SettingsError& error) {
    co_return settings_failure(logs, config, update.has_value(), error.what());
} catch (const std::exception&) {
    co_return settings_failure(logs, config, update.has_value(), "Unexpected configuration error");
}
}
