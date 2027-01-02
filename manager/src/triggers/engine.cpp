#include "engine.h"
#include "hardware.h"
#include "atomic_yaml.h"
#include "instances.h"
#include <algorithm>
#include <cmath>
#include <regex>

namespace manager::triggers {
using nlohmann::json;
using namespace std::chrono;

static void require(bool valid) {
    if (!valid) throw std::invalid_argument("Invalid trigger configuration");
}

static int integer(const json& value, int low, int high) {
    require(value.is_number_integer() && value >= low && value <= high);
    return value.get<int>();
}

static json channel_config(const json& input, bool webhooks) {
    require(input.is_object());
    auto sinks = input.value("custom_sink_names", json::array());
    require(sinks.is_array());
    for (const auto& sink : sinks) require(sink.is_string() && !sink.get_ref<const std::string&>().empty());
    auto delay = input.value("on_delay_seconds", 0.0);
    require(delay >= 0 && delay <= 3600 && std::abs(delay * 10 - std::round(delay * 10)) < 1e-8);
    auto off = integer(input.value("off_delay_seconds", json(60)), 0, 3600);
    json result{{"custom_sink_names", sinks}, {"on_delay_seconds", delay}, {"off_delay_seconds", off}};
    for (auto key : {"webhook_on_url", "webhook_off_url"}) {
        auto url = input.value(key, "");
        require(url.empty() || (webhooks && valid_webhook(url)));
        result[key] = url;
    }
    return result;
}

static json board_config(const json& input) {
    const auto type = input.at("type").get<std::string>();
    auto id = input.at("id").get<std::string>();
    auto prefix = type;
    std::ranges::transform(prefix, prefix.begin(), [](unsigned char c) { return std::toupper(c); });
    static const std::regex identity("(FTDI|GPIO|HID|MODBUS|LCUS|VIRTUAL):[0-9A-F]{8}|FTDISN:[0-9A-F]+");
    require(std::regex_match(id, identity) && (id.starts_with(prefix + ":") ||
            (type == "ftdi" && id.starts_with("FTDISN:"))) && type != "ftdisn");
    auto count = integer(input.at("channel_count"), 1, 16);
    if (type == "ftdi") require(count == 4 || count == 8);
    if (type == "modbus") require(count == 16);
    auto name = input.value("name", id);
    require(!name.empty() && name.size() <= 128);
    json board{{"id", id}, {"name", name}, {"type", type}, {"channel_count", count},
               {"is_port_based", input.value("is_port_based", false)}, {"channels", json::array()}};
    if (type == "gpio") {
        const auto& lines = input.at("lines");
        require(lines.is_array() && int(lines.size()) == count);
        std::set<int> used;
        for (const auto& pin : lines) require(used.insert(integer(pin, 0, 27)).second);
        board["lines"] = lines;
        board["active_low"] = input.value("active_low", false);
    }
    for (auto key : {"startup_behavior", "shutdown_behavior"}) {
        auto mode = input.value(key, "AllOff");
        require(mode == "AllOff" || mode == "AllOn" || mode == "NoChange");
        board[key] = mode;
    }
    auto channels = input.value("channels", json::array());
    require(channels.is_array() && int(channels.size()) <= count);
    channels.get_ref<json::array_t&>().resize(count, json::object());
    for (const auto& ch : channels) board["channels"].push_back(channel_config(ch, type == "virtual"));
    return board;
}

static json read_config(const YAML::Node& node, std::string_view key = "", int depth = 0) {
    // Stop recursive aliases at the deepest field (a custom sink name).
    require(depth <= 6);
    if (node.IsSequence()) {
        auto result = json::array();
        for (auto value : node) result.push_back(read_config(value, key, depth + 1));
        return result;
    }
    if (node.IsMap()) {
        auto result = json::object();
        for (auto item : node) {
            auto field = item.first.as<std::string>();
            result[field] = read_config(item.second, field, depth + 1);
        }
        return result;
    }
    if (key == "enabled" || key == "is_port_based" || key == "active_low") return node.as<bool>();
    if (key == "channel_count" || key == "lines" || key == "off_delay_seconds") return node.as<int>();
    if (key == "on_delay_seconds") return node.as<double>();
    return node.as<std::string>();
}

void Channel::update(const json& config, const std::set<std::string>& playing,
                     Clock::time_point now, bool release) {
    bool wanted = std::ranges::any_of(config.at("custom_sink_names"),
        [&](const json& sink) { return playing.contains(sink.get_ref<const std::string&>()); });
    if (wanted == active && !release) return;
    active = wanted;
    if (forced) return;
    // A timed-out command might have reached the device. Reassert the new
    // target even if it matches our last confirmed level.
    bool uncertain = retry.has_value();
    retry.reset();
    backoff = 1s;
    due = Clock::time_point::max();
    scheduled_off.reset();
    if (!uncertain && active == power) return;
    if (active) due = now + milliseconds(std::lround(config.at("on_delay_seconds").get<double>() * 1000));
    else {
        auto delay = seconds(config.at("off_delay_seconds").get<int>());
        due = now + delay;
        scheduled_off = system_clock::to_time_t(system_clock::now() + delay);
    }
}

bool Engine::Board::set(size_t index, bool on) {
    auto& ch = channels.at(index);
    if (ch.retry != on) ch.backoff = 1s;
    ch.retry.reset();
    ch.due = Clock::time_point::max();
    ch.scheduled_off.reset();
    if (!driver || cancel.stop_requested()) return false;
    try {
        driver->set(index + 1, on, {Clock::time_point::max(), cancel});
        ch.power = on;
        return true;
    } catch (const std::exception&) {
        if (cancel.stop_requested()) return false;
        ch.retry = on;
        ch.due = Clock::now() + ch.backoff;
        if (!on) ch.scheduled_off = system_clock::to_time_t(system_clock::now() + ch.backoff);
        if (logs) logs->append({{}, "error", "triggers", id,
            "Relay or webhook failed on channel " + std::to_string(index + 1) +
            (on ? " (ON)" : " (OFF)") + "; retrying in " + std::to_string(ch.backoff.count()) + "s"});
        ch.backoff = std::min(ch.backoff * 2, 60s);
        return false;
    }
}

bool Engine::Board::behavior(const std::string& mode) {
    if (mode == "NoChange" || !driver) return true;
    bool ok = true;
    for (size_t i = 0; i < channels.size(); ++i)
        if (!set(i, mode == "AllOn")) ok = false;
    return ok;
}

Engine::Engine(boost::asio::thread_pool& pool, std::filesystem::path path, bool mock,
               std::function<void(json)> publish, Factory factory, std::shared_ptr<LogStore> logs)
    : path_(std::move(path)), mock_(mock), open_(std::move(factory)),
      logs_(std::move(logs)), publish_(std::move(publish)), timer_(pool) {}

void Engine::connect(const json& config) {
    auto& board = boards_[config.at("id").get<std::string>()];
    board.id = config.at("id");
    board.logs = logs_;
    board.cancel = stopping_.get_token();
    board.driver.reset();
    board.channels.resize(config.at("channel_count").get<int>());
    if (!config_.at("enabled").get<bool>() || stopping_.stop_requested()) return;
    try {
        board.driver = open_(config, mock_);
        uint16_t levels{};
        try {
            levels = board.driver->initial_levels();
        } catch (const std::exception&) {
            if (logs_) logs_->append({{}, "warn", "triggers", config.at("id"),
                                      "Cannot read relay levels; assuming inactive"});
        }
        for (size_t i = 0; i < board.channels.size(); ++i) {
            auto& ch = board.channels[i];
            bool forced = ch.forced;
            ch = Channel{};
            ch.forced = forced;
            ch.power = levels & (1u << i);
        }
        board.behavior(config.at("startup_behavior"));
        for (size_t i = 0; i < board.channels.size(); ++i) {
            auto& ch = board.channels[i];
            if (ch.forced) board.set(i, true);
        }
    } catch (const FtdiError& error) {
        if (logs_) logs_->append({{}, "error", "triggers", config.at("id"), error.what()});
        board.driver.reset();
    } catch (const std::exception&) {
        if (logs_) logs_->append({{}, "error", "triggers", board.id, "Cannot open relay board"});
        board.driver.reset();
    }
}

void Engine::save(json next) {
    AtomicYaml::write(path_, YAML::Load(next.dump()), true);
    config_ = std::move(next);
}

void Engine::start() {
    if (stopping_.stop_requested()) return;
    if (std::filesystem::exists(path_)) {
        auto saved = read_config(YAML::LoadFile(path_));
        auto list = json::array();
        std::set<std::string> ids;
        require(saved.at("boards").is_array());
        for (const auto& input : saved.at("boards")) {
            auto board = board_config(input);
            require(ids.insert(board.at("id").get<std::string>()).second);
            list.push_back(std::move(board));
        }
        config_ = {{"enabled", saved.value("enabled", false)}, {"boards", list}};
    }
    for (auto& board : config_.at("boards")) connect(board);
    refresh();
}

void Engine::shutdown(Clock::time_point deadline) {
    timer_.cancel();
    // Physical outputs take priority. Split the remaining webhook budget so a
    // single unreachable endpoint cannot consume every other channel's turn.
    for (bool webhooks : {false, true}) {
        auto end = webhooks ? std::min(deadline, Clock::now() + 600ms) : deadline;
        size_t remaining = 0;
        for (const auto& config : config_.at("boards"))
            if ((config.at("type") == "virtual") == webhooks && config.at("shutdown_behavior") != "NoChange")
                remaining += config.at("channels").size();
        for (const auto& config : config_.at("boards")) {
            if ((config.at("type") == "virtual") != webhooks || config.at("shutdown_behavior") == "NoChange")
                continue;
            auto& board = boards_.at(config.at("id").get<std::string>());
            bool on = config_.at("enabled").get<bool>() && config.at("shutdown_behavior") == "AllOn";
            for (size_t i = 0; i < board.channels.size(); ++i) {
                auto now = Clock::now();
                auto until = now + (end - now) / static_cast<int64_t>(remaining--);
                if (!board.driver) continue;
                try {
                    if (now >= end) throw std::runtime_error("Shutdown deadline expired");
                    board.driver->set(i + 1, on, {until, {}});
                } catch (const std::exception&) {
                    if (logs_) logs_->append({{}, "error", "triggers", board.id,
                        "Shutdown command failed on channel " + std::to_string(i + 1)});
                }
            }
        }
    }
    boards_.clear();
    players_.clear();
    config_ = {{"enabled", false}, {"boards", json::array()}};
    publish_(config_);
}

void Engine::playback(std::string id, std::string sink, bool playing) {
    if (playing && !sink.empty()) {
        if (players_.contains(id) && players_.at(id) == sink) return;
        players_[id] = std::move(sink);
    } else if (!players_.erase(id)) return;
    refresh();
}

void Engine::remove_sink(const std::string& name) {
    auto next = config_;
    for (auto& board : next["boards"])
        for (auto& ch : board["channels"])
            std::erase(ch["custom_sink_names"].get_ref<json::array_t&>(), json(name));
    if (next != config_) {
        save(std::move(next));
        refresh();
    }
}

json Engine::snapshot(bool private_fields) const {
    auto result = config_;
    for (auto& board : result["boards"]) {
        const auto& state = boards_.at(board.at("id").get<std::string>());
        board["connected"] = bool(state.driver);
        size_t i = 0;
        for (auto& ch : board["channels"]) {
            const auto& live = state.channels.at(i++);
            ch["power"] = live.power;
            ch["override"] = live.forced;
            ch["scheduled_off_time"] = live.scheduled_off ? json(*live.scheduled_off) : json(nullptr);
            if (!private_fields) {
                ch.erase("webhook_on_url");
                ch.erase("webhook_off_url");
            }
        }
    }
    return result;
}

void Engine::refresh() {
    timer_.cancel();
    if (stopping_.stop_requested()) return;
    std::set<std::string> playing;
    for (auto& [id, sink] : players_) playing.insert(sink);
    auto next = Clock::time_point::max();
    auto now = Clock::now();
    for (const auto& config : config_.at("boards")) {
        auto& board = boards_.at(config.at("id").get<std::string>());
        if (!board.driver) continue;
        for (size_t i = 0; i < board.channels.size(); ++i) {
            auto& ch = board.channels[i];
            if (config_.at("enabled").get<bool>()) ch.update(config.at("channels").at(i), playing, now);
            if (ch.due <= now) board.set(i, ch.retry.value_or(ch.active));
            next = std::min(next, ch.due);
        }
        if (!config_.at("enabled").get<bool>() &&
            std::ranges::none_of(board.channels, [](const Channel& ch) { return ch.retry.has_value(); }))
            board.driver.reset();
    }
    if (next != Clock::time_point::max()) {
        timer_.expires_at(next);
        timer_.async_wait([this](auto ec) { if (!ec) refresh(); });
    }
    publish_(snapshot(false));
}

static AudioResponse relay_failure() {
    return {503, {{"error", "The relay board or webhook did not respond"}}};
}

AudioResponse Engine::request(std::string_view method, std::string_view path, const json& body,
                              bool ingress) try {
    if (stopping_.stop_requested()) return relay_failure();
    if (method == "GET") {
        if (path == "/api/triggers") return {200, snapshot(ingress), true};
        if (path == "/api/triggers/discover") return {200, discover(mock_)};
        return {404};
    }
    if (!ingress) return {403};
    require(body.is_object());
    auto next = config_;
    auto& list = next["boards"];
    if (path == "/api/triggers/enabled" && method == "PUT") {
        bool enabled = body.at("enabled").get<bool>();
        if (enabled != config_.at("enabled")) {
            next["enabled"] = enabled;
            save(std::move(next));
            if (enabled) {
                for (const auto& board : config_.at("boards")) connect(board);
            } else {
                for (auto& [id, state] : boards_) {
                    for (auto& ch : state.channels) ch.forced = ch.active = false;
                    state.behavior("AllOff");
                }
            }
        }
    } else if (path == "/api/triggers/boards" && method == "POST") {
        auto input = body;
        if (input.at("type") == "virtual") {
            auto suffix = new_guid().substr(0, 8);
            std::ranges::transform(suffix, suffix.begin(), [](unsigned char c) { return std::toupper(c); });
            input["id"] = "VIRTUAL:" + suffix;
            input["is_port_based"] = false;
        } else if (input.at("type") == "ch340") {
            auto id = input.at("id").get<std::string>();
            require(id.starts_with("CH340:") && id.size() == 14);
            if (boards_.contains("LCUS:" + id.substr(6)) || boards_.contains("MODBUS:" + id.substr(6)))
                return {409};
            auto device = identify_serial(id, mock_);
            if (device.is_null()) return {400, {{"error", "No supported relay responded on this serial port"}}};
            input.update(device);
            input["is_port_based"] = true;
        } else {
            auto devices = discover(mock_);
            auto found = std::ranges::find_if(devices, [&](auto& item) {
                return item.at("id") == input.at("id") && item.at("type") == input.at("type");
            });
            if (found == devices.end()) return {404};
            input["is_port_based"] = found->at("is_port_based");
            if (input["type"] == "gpio") input["channel_count"] = input.at("lines").size();
            else if (input["type"] != "ftdi" || !input.contains("channel_count"))
                input["channel_count"] = found->at("channel_count");
        }
        auto board = board_config(input);
        if (boards_.contains(board.at("id").get<std::string>())) return {409};
        list.push_back(board);
        save(std::move(next));
        connect(board);
    } else {
        static const std::regex route("/api/triggers/boards/([^/]+)(/reconnect|/([1-9][0-9]?)/(override|test))?");
        std::cmatch match;
        if (!std::regex_match(path.begin(), path.end(), match, route)) return {404};
        auto id = match[1].str();
        auto it = std::ranges::find_if(list, [&](auto& entry) { return entry.at("id") == id; });
        if (it == list.end()) return {404};
        auto& state = boards_.at(id);
        if (!match[2].matched && method == "DELETE") {
            if (!state.behavior("AllOff")) {
                refresh();
                return relay_failure();
            }
            list.erase(it);
            save(std::move(next));
            boards_.erase(id);
        } else if (!match[2].matched && method == "PUT") {
            for (auto key : {"name", "startup_behavior", "shutdown_behavior", "channels"})
                if (body.contains(key)) (*it)[key] = body.at(key);
            if (body.contains("channels")) require(body.at("channels").size() == state.channels.size());
            auto board = board_config(*it);
            *it = board;
            save(std::move(next));
            if (state.driver && board.at("type") == "virtual") state.driver = open_(board, mock_);
        } else if (match[2] == "/reconnect" && method == "POST") {
            if (!config_.at("enabled").get<bool>()) return {409};
            connect(*it);
            if (!state.driver) {
                refresh();
                return relay_failure();
            }
        } else if (match[3].matched) {
            auto index = size_t(std::stoi(match[3]) - 1);
            if (index >= state.channels.size()) return {404};
            if (!config_.at("enabled").get<bool>()) return {409};
            if (!state.driver) return relay_failure();
            auto& ch = state.channels[index];
            if (match[4] == "override" && method == "PUT") {
                bool enabled = body.at("enabled").get<bool>();
                if (enabled != ch.forced) {
                    ch.forced = enabled;
                    if (enabled) state.set(index, true);
                    else {
                        std::set<std::string> playing;
                        for (auto& [player, sink] : players_) playing.insert(sink);
                        ch.update(it->at("channels").at(index), playing, Clock::now(), true);
                    }
                }
            } else if (match[4] == "test" && method == "POST") {
                bool on = body.at("on").get<bool>();
                if (ch.forced && !on) return {409};
                state.set(index, on);
            } else return {405};
            refresh();
            if (ch.retry) {
                return relay_failure();
            }
            return {200, snapshot(true), true};
        } else return {405};
    }
    refresh();
    return {200, snapshot(true), true};
} catch (const FtdiError& error) {
    if (logs_) logs_->append({{}, "error", "triggers", "discovery", error.what()});
    return {503, {{"error", error.what()}}};
} catch (const json::exception&) {
    return {400};
} catch (const std::invalid_argument&) {
    return {400};
} catch (const std::exception&) {
    return relay_failure();
}
}
