#include "instances.h"
#include "atomic_yaml.h"
#include "settings.h"
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <unistd.h>

namespace manager {
namespace fs = std::filesystem;

std::string pulse_format(std::string formats) {
    // The catalog already limits remaps. Only Opus needs a codec-specific cap.
    for (size_t start = 0; start < formats.size();) {
        auto end = formats.find(',', start);
        auto sep = formats.rfind(':', end);
        if (sep == formats.npos || sep < start) return {};
        auto channels = std::string_view(formats).substr(sep + 1, end - sep - 1);
        if (formats.compare(start, 5, "opus:") == 0 && channels != "1" && channels != "2") {
            formats.replace(sep + 1, end - sep - 1, "2");
            end = sep + 2;
        }
        if (end == formats.npos) break;
        start = end + 1;
    }
    return formats;
}

static void validate_audio_options(const Instance& p) {
    if (p.channel_map) {
        std::set<std::string_view> remaining{"fl", "fr", "fc", "lfe", "rl", "rr", "sl", "sr"};
        std::string_view list = *p.channel_map;
        for (;;) {
            auto comma = list.find(',');
            if (!remaining.erase(list.substr(0, comma)))
                throw std::invalid_argument("Invalid channel_map speaker");
            if (comma == list.npos) break;
            list.remove_prefix(comma + 1);
        }
        const bool surround51 = remaining.size() == 2 && remaining.contains("sl") &&
                                remaining.contains("sr");
        if (p.source || (!remaining.empty() && !surround51))
            throw std::invalid_argument("Expected a 5.1 or 7.1 player channel_map");
    }
    if (p.signal_threshold && (!p.source || !std::isfinite(*p.signal_threshold) ||
                               *p.signal_threshold < -100 || *p.signal_threshold > 0))
        throw std::invalid_argument("Expected line-in signal_threshold in -100..0 dBFS");
}

Formats format_catalog(Capabilities caps, bool remap) {
    auto count = std::max<size_t>(1, caps.channels);
    auto channels = std::to_string(remap ? std::min<size_t>(2, count) : count);
    if (caps.inferred) return {"pcm:48000:16:" + channels};
    Formats result;
    static constexpr unsigned rates[]{22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000};
    for (std::string codec : {"flac", "pcm"}) {
        for (auto rate : caps.rates) {
            if (std::ranges::find(rates, rate) == std::end(rates)) continue;
            for (auto depth : caps.bit_depths) {
                if (depth != 16 && depth != 24 && !(depth == 32 && codec == "pcm")) continue;
                result.push_back(codec + ":" + std::to_string(rate) + ":" +
                                 std::to_string(depth) + ":" + channels);
            }
        }
    }
    if ((remap || count <= 2) && caps.rates.contains(48000) && caps.bit_depths.contains(16))
        result.push_back("opus:48000:16:" + channels);
    if (result.empty()) return {"pcm:48000:16:" + channels};
    return result;
}

std::string new_guid() {
    return boost::uuids::to_string(boost::uuids::random_generator()());
}

bool valid_id(std::string_view id) {
    return !id.empty() && id.size() <= 40 &&
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
            == id.npos;
}

static fs::path file(const ConfigPaths& paths, bool source) {
    return paths.config().parent_path() / (source ? "line-ins.yaml" : "players.yaml");
}

void InstanceStore::allocate(Instances& items) const {
    std::set<unsigned> used{paths.port};
    auto reserve = [&](unsigned port, const std::string& id) {
        if (port && (port < 1024 || !used.insert(port).second))
            throw std::invalid_argument("Port conflict for " + id + ": " + std::to_string(port));
    };
    auto free_port = [&](unsigned port) -> uint16_t {
        while (port <= 65535 && !used.insert(port).second) ++port;
        if (port > 65535) throw std::invalid_argument("No free port");
        return port;
    };
    for (auto& [id, p] : items) {
        reserve(p.port, id);
        if (!pairing_port_ || p.paired || p.source) p.pairing_port = 0;
        else if (p.legacy) p.pairing_port = pairing_port_;
        if (p.legacy) reserve(p.pairing_port, id);
    }
    // The validated Basic endpoint takes precedence over old allocated ports.
    for (auto& [id, p] : items) {
        if (!p.legacy && p.pairing_port &&
            (p.pairing_port < 1024 || !used.insert(p.pairing_port).second))
            p.pairing_port = 0;
    }
    for (auto& [id, p] : items)
        if (!p.port) p.port = free_port(p.source ? base_source_port : base_player_port);
    for (auto& [id, p] : items)
        if (pairing_port_ && !p.source && !p.paired && !p.pairing_port)
            p.pairing_port = free_port(8930);
}

template<class T>
static T setting(const YAML::Node& node, const char* key, T fallback) {
    return node[key] ? node[key].as<T>() : fallback;
}

void InstanceStore::read_settings(const YAML::Node& config) {
    base_player_port = setting<uint16_t>(config, "base_player_port", 8928);
    base_source_port = setting<uint16_t>(config, "base_source_port", 8950);
    reset_sinks = setting(config, "reset_sinks", true);
    buffer_ms = read_buffer_ms(config);
    if (base_player_port < 1024 || base_source_port < 1024)
        throw std::invalid_argument("Invalid port range");
}

Instances InstanceStore::load() {
    read_basic();
    read_settings(YAML::LoadFile(paths.config()));
    Instances items;
    std::set<std::string> identities;
    for (bool source : {false, true}) try {
        auto path = file(paths, source);
        if (!fs::exists(fs::symlink_status(path))) {
            if (!source) items.emplace("basic", basic_player());
            continue;
        }
        if (!fs::is_regular_file(path))
            throw std::runtime_error(path.filename().string() + " is not a regular file");
        auto list = YAML::LoadFile(path);
        if (list.IsNull()) continue;
        if (!list.IsSequence()) throw std::invalid_argument(path.filename().string() + ": expected list");
        for (auto node : list) {
            Instance p;
            p.source = source;
            p.id = node["id"].as<std::string>();
            p.name = node["name"].as<std::string>();
            p.identity_guid = node["identity_guid"].as<std::string>();
            p.legacy = node["state_dir_override"].IsDefined();
            if (!valid_id(p.id) || !valid_id(p.identity_guid) || items.contains(p.id) ||
                !identities.insert(p.identity_guid).second ||
                (p.legacy && (source || p.id != "basic" ||
                 node["state_dir_override"].as<std::string>() != paths.state().string())))
                throw std::invalid_argument("Invalid instance identity");
            p.device = node[source ? "source" : "device"].as<std::string>("");
            p.format = node["format"].as<std::string>("");
            if (node["channel_map"]) p.channel_map = node["channel_map"].as<std::string>();
            if (node["signal_threshold"]) p.signal_threshold = node["signal_threshold"].as<double>();
            validate_audio_options(p);
            if (!source) p.buffer_ms = read_buffer_ms(node);
            if (node["server"]) p.server = node["server"].as<std::string>();
            p.port = setting<uint16_t>(node, "port", 0);
            p.pairing_port = setting<uint16_t>(node, "pairing_port", 0);
            p.paired = setting(node, "paired", false);
            p.enabled = setting(node, "enabled", true);
            p.auto_resume = setting(node, "auto_resume", false);
            p.hook_start = node["hook_start"].as<std::string>("");
            p.hook_stop = node["hook_stop"].as<std::string>("");
            items.emplace(p.id, p);
        }
    } catch (const YAML::BadFile&) {
        throw std::runtime_error("Cannot read " + file(paths, source).filename().string());
    } catch (const YAML::Exception& e) {
        auto message = "Invalid " + file(paths, source).filename().string();
        if (!e.mark.is_null()) message += " at line " + std::to_string(e.mark.line + 1);
        throw std::runtime_error(message);
    }
    allocate(items);
    return items;
}

void InstanceStore::save(const Instances& items, bool source) const {
    YAML::Node list(YAML::NodeType::Sequence);
    for (auto& [id, p] : items) {
        if (p.source != source) continue;
        validate_audio_options(p);
        YAML::Node node;
        node["id"] = id;
        node["name"] = p.name;
        node["identity_guid"] = p.identity_guid;
        node["port"] = p.port;
        node["enabled"] = p.enabled;
        if (p.server) node["server"] = *p.server;
        node[source ? "source" : "device"] = p.device;
        if (p.channel_map) node["channel_map"] = *p.channel_map;
        if (p.signal_threshold) node["signal_threshold"] = *p.signal_threshold;
        if (!source) {
            if (p.buffer_ms) node["buffer_ms"] = *p.buffer_ms;
            node["format"] = p.format;
            node["auto_resume"] = p.auto_resume;
            node["paired"] = p.paired;
            if (p.pairing_port) node["pairing_port"] = p.pairing_port;
            if (p.legacy) node["state_dir_override"] = paths.state().string();
            if (!p.hook_start.empty()) node["hook_start"] = p.hook_start;
            if (!p.hook_stop.empty()) node["hook_stop"] = p.hook_stop;
        }
        list.push_back(node);
    }
    AtomicYaml::write(file(paths, source), list, true);
}

void InstanceStore::read_basic() {
    basic_.clear();
    pairing_address_.clear();
    pairing_port_ = 0;
    std::ifstream input(paths.basic_conf);
    for (std::string line; std::getline(input, line);) {
        auto sep = line.find(" = ");
        if (sep != line.npos) basic_[line.substr(0, sep)] = line.substr(sep + 3);
    }
    basic_buffer_ms_.reset();
    if (auto buffer = basic_.extract("buffer-ms"); !buffer.empty()) {
        auto& text = buffer.mapped();
        int ms{};
        auto end = text.data() + text.size();
        auto parsed = std::from_chars(text.data(), end, ms);
        if (parsed.ec != std::errc{} || parsed.ptr != end || ms < 10 || ms > 2000)
            throw std::invalid_argument("Invalid Basic buffer-ms");
        basic_buffer_ms_ = ms;
    }
    // The launcher omits this option when pairing is disabled or the HAOS
    // bridge is absent. Keep the address, including brackets for IPv6.
    auto endpoint = basic_.extract("pairing-token-endpoint");
    if (endpoint.empty()) return;
    auto& value = endpoint.mapped();
    auto colon = value.rfind(':');
    if (colon == value.npos || !colon) throw std::invalid_argument("Invalid pairing endpoint");
    auto end = value.data() + value.size();
    auto port = std::from_chars(value.data() + colon + 1, end, pairing_port_);
    if (port.ec != std::errc{} || port.ptr != end || pairing_port_ < 1024)
        throw std::invalid_argument("Invalid pairing port");
    pairing_address_ = value.substr(0, colon);
}

Instance InstanceStore::basic_player() const {
    Instance p;
    p.id = "basic";
    p.name = basic_.contains("name") ? basic_.at("name") : "Local Audio";
    p.legacy = true;
    p.identity_guid = new_guid();
    p.port = paths.basic.port.value_or(base_player_port);
    if (auto it = basic_.find("output"); it != basic_.end() && it->second.starts_with("pulse:"))
        p.device = it->second.substr(6);
    if (basic_.contains("audio-format")) p.format = basic_.at("audio-format");
    return p;
}

void InstanceStore::promote() {
    if (AtomicYaml::advanced(paths.config()))
        throw std::runtime_error("Advanced mode is already configured");
    YAML::Node config;
    if (fs::exists(paths.config())) {
        config = YAML::LoadFile(paths.config());
        read_settings(config);
    }
    read_basic();
    Instances items{{"basic", basic_player()}};
    allocate(items);
    save(items, false);
    config["advanced_mode"] = true;
    config["base_player_port"] = base_player_port;
    config["base_source_port"] = base_source_port;
    config["reset_sinks"] = reset_sinks;
    config.remove("buffer_seconds");
    if (buffer_ms) config["buffer_ms"] = *buffer_ms;
    AtomicYaml::write(paths.config(), config);
}

void InstanceStore::reset(bool archive) {
    auto dir = paths.config().parent_path();
    auto moved = paths.data / ("advanced-" + new_guid());
    fs::rename(dir, moved);
    if (!archive) fs::remove_all(moved);
}

fs::path InstanceStore::state(const Instance& p) const {
    if (p.legacy) return paths.state();
    return paths.state() / (p.source ? "sources" : "players") / p.identity_guid;
}
fs::path InstanceStore::socket(const Instance& p) const {
    auto legacy = paths.basic.control_socket.empty() ? paths.run / "socket/control.sock"
                                                      : paths.basic.control_socket;
    if (p.legacy) return legacy;
    auto path = paths.run / "socket" / (p.id + ".sock");
    if (path == legacy) path += ".instance";
    return path;
}
fs::path InstanceStore::conf(const Instance& p) const {
    return paths.run / "players" / (p.id + ".conf");
}

static void owner(const fs::path& path, const ManagedProcessSpec& user) {
    if (user.uid && chown(path.c_str(), *user.uid, *user.gid))
        throw std::system_error(errno, std::generic_category(), "chown");
}

void InstanceStore::prepare(const Instance& p) const {
    auto dir = state(p);
    if (!p.legacy) {
        if (fs::is_symlink(dir) || fs::is_symlink(dir.parent_path()))
            throw std::invalid_argument("Invalid state directory");
        fs::create_directories(dir);
        fs::permissions(dir, fs::perms::owner_all);
        owner(dir, paths.basic);
    } else fs::create_directories(dir);
    fs::create_directories(socket(p).parent_path());
}

std::optional<int> InstanceStore::effective_buffer(const Instance& p) const {
    if (p.buffer_ms) return p.buffer_ms;
    if (buffer_ms) return buffer_ms;
    return p.legacy ? basic_buffer_ms_ : std::nullopt;
}

ManagedProcessSpec InstanceStore::render(const Instance& p, const std::string& sink) const {
    validate_audio_options(p);
    auto spec = paths.basic;
    spec.id = p.id;
    spec.name = p.name;
    spec.port = p.port;
    spec.redact_pairing_stderr = p.source;
    spec.restart_policy = RestartPolicy::ExponentialBackoff;
    spec.state_dir = state(p);
    spec.control_socket = socket(p);
    spec.args = {"--config", conf(p), "--state-dir", spec.state_dir,
                 "--control-socket", spec.control_socket};
    auto options = p.legacy ? basic_ : Properties{};
    if (p.server) options["server"] = *p.server;
    else if (basic_.contains("server")) options["server"] = basic_.at("server");
    options.erase("audio-format");
    options["name"] = p.name;
    options["manufacturer"] = "Open Home Foundation";
    options["product-name"] = "Local Audio";
    options["port"] = std::to_string(p.port);
    if (p.source) {
        spec.args.insert(spec.args.end(), {"-o", "null", "--input", "pulse:" + p.device});
        if (p.signal_threshold)
            spec.args.insert(spec.args.end(), {"--signal-threshold", std::format("{}", *p.signal_threshold)});
    } else {
        if (p.channel_map) spec.args.insert(spec.args.end(), {"--channel-map", *p.channel_map});
        if (auto ms = effective_buffer(p)) options["buffer-ms"] = std::to_string(*ms);
        if (!sink.empty()) options["output"] = "pulse:" + sink;
        else if (!options.contains("output")) options["output"] = "pulse";
        if (!p.format.empty()) {
            auto format = options["output"].starts_with("pulse") ? pulse_format(p.format) : p.format;
            spec.args.insert(spec.args.end(), {"--audio-format", format});
        }
        if (pairing_port_ && p.pairing_port && !p.paired) spec.args.insert(spec.args.end(),
            {"--pairing-token-endpoint", pairing_address_ + ":" + std::to_string(p.pairing_port)});
        // Only a validated id and fixed verb enter the shell. User hooks come from
        // trusted local configuration, never HTTP input.
        spec.env_overrides["LOCAL_AUDIO_EVENTS"] = paths.run / "trigger-events.sock";
        for (std::string event : {"start", "stop"}) {
            auto& hook = options["hook-" + event];
            auto& saved = event == "start" ? p.hook_start : p.hook_stop;
            if (!saved.empty()) hook = saved;
            hook = "/usr/bin/local-audio-manager --trigger " + p.id + " " + event +
                   (hook.empty() ? "" : "; " + hook);
        }
    }
    std::string text;
    for (auto& [key, value] : options) {
        if (value.find_first_of("\r\n\0", 0, 3) != value.npos)
            throw std::invalid_argument("Invalid config value");
        text += key + " = " + value + "\n";
    }
    AtomicYaml::write_text(conf(p), text, 0600);
    owner(conf(p), spec);
    return spec;
}
}
