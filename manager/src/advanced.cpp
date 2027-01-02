#include "advanced.h"
#include "atomic_yaml.h"
#include "settings.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <algorithm>

namespace manager {
namespace asio = boost::asio;
namespace fs = std::filesystem;
using nlohmann::json;
using asio::awaitable;
using asio::use_awaitable;

Advanced::Advanced(asio::io_context& io, const ConfigPaths& paths, ProcessSupervisor& supervisor,
                   asio::thread_pool& worker, std::optional<AudioApi>& audio,
                   std::shared_ptr<LogStore> logs, HidButtons::Open mock_input)
    : io_(io), store_{paths}, supervisor_(supervisor), worker_(worker), audio_(audio),
      logs_(std::move(logs)), mock_input_(std::move(mock_input)),
      relays_(relay_worker_, paths.config().parent_path() / "triggers.yaml", paths.mock_hardware,
          [this](json state) {
              asio::post(io_, [this, state = std::move(state)] {
                  trigger_state_ = state;
                  if (progress_) progress_();
              });
          }, triggers::open_board, logs_) {
    try {
        active_ = AtomicYaml::advanced(paths.config());
    } catch (const std::exception& error) {
        startup_error_ = error.what();
        phases_ = {"failed"};
        failure(std::current_exception());
    }
}

Advanced::~Advanced() {
    stop_hid();
    if (events_) events_->close();
    shutdown_triggers();
    relay_worker_.join();
}

void Advanced::shutdown_triggers() {
    if (!relays_.interrupt()) return;
    auto deadline = triggers::Clock::now() + std::chrono::milliseconds(1750);
    asio::post(relay_worker_, [this, deadline] { relays_.shutdown(deadline); });
}

awaitable<void> Advanced::trigger_lifecycle(bool start) {
    if (start) relays_.start();
    else relays_.shutdown();
    co_return;
}

awaitable<void> Advanced::start_triggers() {
    phase("triggers");
    try {
        co_await asio::co_spawn(relay_worker_, trigger_lifecycle(true), use_awaitable);
        triggers_ready_ = true;
    } catch (const std::exception&) {
        // Parser errors may quote private webhook URLs.
        trigger_error_ = "Cannot load triggers.yaml. Check the trigger configuration and restart.";
        logs_->append({{}, "error", "triggers", "manager", trigger_error_});
    }
    phase("hidbuttons");
    sync_hid();
    phase("mqtt");
}

awaitable<AudioResponse> Advanced::trigger_request(std::string method, std::string path,
                                                   std::string body, bool ingress) {
    co_return relays_.request(method, path, body.empty() ? json::object() : json::parse(body),
                              ingress);
}

static awaitable<void> unassign(triggers::Engine& engine, std::string name) {
    engine.remove_sink(name);
    co_return;
}

awaitable<void> Advanced::remove_sink(std::string name) {
    co_await asio::co_spawn(relay_worker_, unassign(relays_, name), use_awaitable);
}

static const Sink* find_sink(const Inventory& devices, const std::string& device) {
    for (auto& sink : devices.audio.sinks)
        if (sink.name == device || sink_id(devices.audio, sink).key == device) return &sink;
    return nullptr;
}

fs::path Advanced::hid_target(const std::string& key) const {
    auto current = devices_.hid.find(key);
    auto input = hid_.find(key);
    if (current == devices_.hid.end() || input == hid_.end() ||
        current->second.identifiers != input->second.identifiers) return {};
    fs::path target;
    for (auto& [id, player] : items_) {
        if (player.source || !player.enabled || player.waiting || !supervisor_.managed(id)) continue;
        if (!hid_matches_output(devices_.audio, key, player.device)) continue;
        if (!target.empty()) return {}; // Never guess between two players on the same output.
        target = store_.socket(player);
    }
    return target;
}

void Advanced::stop_hid() {
    for (auto& [key, input] : hid_) input.listener->stop();
    hid_.clear();
}

void Advanced::sync_hid() {
    std::erase_if(hid_, [this](auto& item) {
        auto current = devices_.hid.find(item.first);
        if (current != devices_.hid.end() && current->second.identifiers == item.second.identifiers)
            return false;
        item.second.listener->stop();
        return true;
    });
    if (store_.paths.mock_hardware && !mock_input_) return;
    for (auto& [key, id] : devices_.hid) {
        if (hid_.contains(key)) continue;
        auto open = mock_input_;
        if (!store_.paths.mock_hardware)
            open = [id] { return HidButtons::open_device(id); };
        auto listener = std::make_shared<HidButtons>(io_, std::move(open),
            [this, key] { return hid_target(key); },
            [this, id](const std::string& path, int error) {
                asio::post(worker_, [&audio = audio_, logs = logs_, id, path, error] {
                    try { audio->hid_connection(id, path, error); }
                    catch (const std::exception&) {
                        logs->append({{}, "error", "audio", "manager", "Cannot save HID input state"});
                    }
                });
            });
        hid_.emplace(key, Input{id.identifiers, listener});
        listener->start();
    }
}

void Advanced::playback(const std::string& id, bool playing) {
    auto it = items_.find(id);
    if (it == items_.end() || it->second.source) return;
    auto sink = find_sink(devices_, it->second.device);
    auto name = sink ? sink->name : it->second.device;
    asio::post(relay_worker_, [this, id, name, playing] { relays_.playback(id, name, playing); });
}

static std::optional<uint32_t> source_index(const Inventory& devices, const Instance& p) {
    auto& sources = devices.audio.sources;
    auto it = std::ranges::find(sources, p.device, &Source::name);
    if (it == sources.end()) return {};
    return it->index;
}

static bool missing(const Inventory& devices, const Instance& p) {
    if (!devices.audio.available) return true;
    if (!p.source) return !p.device.empty() && !find_sink(devices, p.device);
    return !source_index(devices, p);
}

static Formats catalog(const Inventory& devices, const Sink& sink) {
    return format_catalog(devices.formats.at(sink.name), sink.driver == "module-remap-sink.c");
}

awaitable<Inventory> Advanced::inventory(bool boot, bool hardware) {
    if (boot) {
        audio_->apply_saved_settings([this](std::string phase) {
            asio::post(io_, [this, phase] { this->phase(phase); });
        }, store_.reset_sinks);
    } else if (hardware) audio_->apply_saved_settings();
    co_return audio_->inventory();
}

void Advanced::failure(std::exception_ptr error, const std::string& id) {
    std::string reason;
    try {
        std::rethrow_exception(error);
    } catch (const YAML::Exception& e) {
        // YAML diagnostics can quote input, including server credentials.
        reason = "Invalid YAML at line " + std::to_string(e.mark.line + 1);
    } catch (const std::exception& e) {
        reason = e.what();
    }
    logs_->append({{}, "error", "advanced", id, "Could not apply settings for " + id + ": " + reason});
}

void Advanced::phase(std::string name) {
    phases_.push_back(std::move(name));
    progress_();
}

void Advanced::start(std::function<void()> progress) {
    progress_ = std::move(progress);
    if (!active_) return;
    busy_ = true;
    phases_.clear();
    asio::co_spawn(io_, restore(), [this](std::exception_ptr error) {
        if (error) {
            failure(error);
            phase("failed");
        }
        release();
    });
}

awaitable<void> Advanced::restore() {
    try {
        items_ = store_.load();
    } catch (const YAML::Exception&) {
        startup_error_ = "Invalid config.yaml; repair and restart";
        throw;
    } catch (const std::exception& error) {
        startup_error_ = std::string("Cannot load saved instances: ") + error.what() + "; repair and restart";
        throw;
    }
    events_ = std::make_shared<TriggerEvents>(io_, store_.paths.run / "trigger-events.sock",
        store_.paths.basic.uid, [this](std::string id, bool started) {
            playback(id, started);
            if (items_.contains(id) && trigger_) trigger_(id, started);
        });
    events_->listen();
    devices_ = co_await asio::co_spawn(worker_, inventory(true), use_awaitable);
    boot_pending_ = !devices_.audio.available;
    if (boot_pending_) phase("unavailable");
    for (bool source : {false, true}) {
        if (!boot_pending_) phase(source ? "lineins" : "players");
        store_.save(items_, source);
        for (auto& [id, p] : items_) {
            if (p.source != source) continue;
            try {
                store_.prepare(p);
                launch(p);
            } catch (const std::exception&) {
                failure(std::current_exception(), id);
            }
        }
    }
    if (!boot_pending_) co_await start_triggers();
}

void Advanced::release() {
    busy_ = false;
    if (std::exchange(dirty_, false)) changed();
    start_mqtt_queue();
}

void Advanced::enqueue_mqtt(MqttCommand command) {
    if (mqtt_queue_.size() >= 128) {
        logs_->append({{}, "error", "mqtt", "manager", "Command queue full: " + command.path});
        return;
    }
    mqtt_queue_.push_back(std::move(command));
    start_mqtt_queue();
}

void Advanced::start_mqtt_queue() {
    if (busy_ || draining_mqtt_ || mqtt_queue_.empty()) return;
    draining_mqtt_ = true;
    asio::co_spawn(io_, drain_mqtt_queue(), [this](std::exception_ptr error) {
        draining_mqtt_ = false;
        if (error) failure(error);
        start_mqtt_queue();
    });
}

awaitable<void> Advanced::drain_mqtt_queue() {
    // release() resumes the queue after startup, reconciliation or an HTTP mutation.
    while (!busy_ && !mqtt_queue_.empty()) {
        auto cmd = std::move(mqtt_queue_.front());
        mqtt_queue_.pop_front();
        auto result = co_await request(cmd.method, cmd.path, "", cmd.body.dump(), store_.paths.writable());
        if (result.status >= 400)
            logs_->append({{}, "error", "mqtt", "manager", cmd.method + " " + cmd.path +
                           " failed (status " + std::to_string(result.status) + ")"});
    }
}

void Advanced::changed(bool hardware) {
    if (!active_ || !startup_error_.empty()) return;
    hardware_changed_ |= hardware;
    if (busy_) {
        dirty_ = true;
        return;
    }
    busy_ = true;
    asio::co_spawn(io_, reconcile(), [this](std::exception_ptr error) {
        if (error) failure(error);
        release();
    });
}

awaitable<void> Advanced::reconcile() {
    if (boot_pending_) phases_.clear();
    devices_ = co_await asio::co_spawn(worker_,
        inventory(boot_pending_, std::exchange(hardware_changed_, false)), use_awaitable);
    if (!boot_pending_) sync_hid();
    if (boot_pending_) {
        if (!devices_.audio.available) {
            phase("unavailable");
            co_return;
        }
        boot_pending_ = false;
        for (auto name : {"players", "lineins"}) phase(name);
        co_await start_triggers();
    }
    using Clock = std::chrono::steady_clock;
    auto next = Clock::time_point::max();
    for (auto& [id, p] : items_) {
        if (!p.enabled) continue;
        bool absent = missing(devices_, p);
        // A quick replug can replace a source under the same name between snapshots.
        bool replaced = p.source && !p.waiting && p.source_index != source_index(devices_, p);
        if (absent || replaced) {
            if (!p.waiting) p.resume_pending = p.auto_resume && supervisor_.playing(id);
            p.ready_at.reset();
            p.waiting = true;
            co_await supervisor_.stop(id);
            playback(id, false);
            if (absent) continue;
        }
        if (p.waiting) {
            if (!p.ready_at) p.ready_at = Clock::now() + std::chrono::milliseconds(1500);
            if (*p.ready_at > Clock::now()) {
                next = std::min(next, *p.ready_at);
                continue;
            }
            try { launch(p); }
            catch (const std::exception&) { failure(std::current_exception(), id); }
        }
    }
    debounce_.cancel();
    if (next != Clock::time_point::max()) {
        debounce_.expires_at(next);
        debounce_.async_wait([this](auto ec) { if (!ec) changed(); });
    }
}

void Advanced::launch(Instance& p) {
    p.ready_at.reset();
    p.waiting = p.enabled && missing(devices_, p);
    if (!p.enabled || p.waiting) return;
    if (p.source) p.source_index = source_index(devices_, p);
    auto sink = p.source ? nullptr : find_sink(devices_, p.device);
    auto launch = p;
    if (sink && !p.format.empty()) {
        auto available = catalog(devices_, *sink);
        launch.format = pulse_format(p.format, &available);
        if (launch.format != p.format)
            logs_->append({{}, "warn", "advanced", p.id,
                "Adjusted unsupported saved audio formats for " + sink->name + ": using " +
                (launch.format.empty() ? "automatic negotiation" : launch.format)});
    }
    p.effective_format = launch.format;
    auto spec = store_.render(launch, sink ? sink->name : "");
    spec.on_status = [this, id = p.id](const PlayerStatusKv& status) { this->status(id, status); };
    supervisor_.start(std::move(spec));
}

void Advanced::status(const std::string& id, const PlayerStatusKv& status) {
    auto it = items_.find(id);
    if (it == items_.end() || it->second.source) return;
    auto& p = it->second;
    playback(id, supervisor_.playing(id));
    if (!p.paired && status.paired_servers.value_or(0) > 0) {
        p.paired = true;
        p.pairing_port = 0;
        try { store_.save(items_, false); }
        catch (const std::exception&) { failure(std::current_exception(), id); }
    }
    if (p.auto_resume && p.resume_pending && status.connected) {
        p.resume_pending = false;
        asio::co_spawn(io_, ControlSocket::send_command(store_.socket(p), "play"), asio::detached);
    }
}

size_t Advanced::player_count() const {
    if (!active_) return supervisor_.size();
    return std::ranges::count_if(items_, [](const auto& pair) { return !pair.second.source; });
}

json Advanced::players(bool sources) const {
    auto live = supervisor_.players();
    if (!active_) return sources ? json::array() : live;
    auto result = json::array();
    for (auto& [id, p] : items_) {
        if (p.source != sources) continue;
        json item = {{"running", false}};
        for (auto& status : live)
            if (status["id"] == id) item = status;
        item["id"] = id;
        item["name"] = p.name;
        item["port"] = p.port;
        item["enabled"] = p.enabled;
        item["identity_guid"] = p.identity_guid;
        item[sources ? "source" : "device"] = p.device;
        if (sources) {
            item["signal_threshold"] = p.signal_threshold ? json(*p.signal_threshold) : json(nullptr);
        } else {
            item["channel_map"] = p.channel_map ? json(*p.channel_map) : json(nullptr);
            auto ms = store_.effective_buffer(p);
            item["buffer_ms"] = ms ? json(*ms) : json(nullptr);
            item["format"] = p.format;
            if (!p.device.empty() && !p.format.empty()) item["effective_format"] = p.effective_format;
            item["auto_resume"] = p.auto_resume;
            if (p.pairing_port) item["pairing_port"] = p.pairing_port;
        }
        if (p.waiting) item["state"] = "WaitingForDevice";
        else if (!p.enabled) item["state"] = "Stopped";
        else if (!item["running"].get<bool>()) item["state"] = "Backoff";
        result.push_back(std::move(item));
    }
    return result;
}

static int number(const json& value, int high) {
    if (!value.is_number_integer() || value.get<double>() < 0 || value.get<double>() > high)
        throw std::invalid_argument("Invalid number");
    return value.get<int>();
}

static std::string text(const json& value) {
    auto s = value.get<std::string>();
    if (s.empty() || s.size() > 255 || s.find_first_of("\r\n\0", 0, 3) != s.npos)
        throw std::invalid_argument("Invalid text");
    return s;
}

static std::string ordered_formats(const json& value, const Formats& available) {
    auto list = value.is_array() ? value : json::array({value});
    std::string result;
    for (auto& entry : list) {
        auto format = text(entry);
        if (std::ranges::find(available, format) == available.end())
            throw std::invalid_argument("Unsupported format");
        if (!result.empty()) result += ",";
        result += format;
    }
    return result;
}

// Serialize config publication/removal with card and sink store operations.
awaitable<void> Advanced::change_mode(bool promote, bool archive) {
    if (promote) store_.promote();
    else store_.reset(archive);
    co_return;
}

awaitable<AudioResponse> Advanced::mutate(std::string method, std::string path, const json& body) {
    if (path == "/api/settings" || path == "/api/mqtt") {
        if (method != "PUT") co_return AudioResponse{405};
        auto result = co_await asio::co_spawn(worker_,
            settings_request(*logs_, store_.paths.config(), path, body), use_awaitable);
        if (path == "/api/settings" && result.status == 200) {
            store_.reset_sinks = result.body.at("reset_sinks");
            store_.base_player_port = result.body.at("base_player_port");
            store_.base_source_port = result.body.at("base_source_port");
            auto& value = result.body.at("buffer_ms");
            std::optional<int> next;
            if (!value.is_null()) next = value.get<int>();
            if (next != store_.buffer_ms) {
                std::map<std::string, std::optional<int>> previous;
                for (auto& [id, p] : items_)
                    if (!p.source && supervisor_.managed(id)) previous[id] = store_.effective_buffer(p);
                store_.buffer_ms = next;
                for (auto& [id, before] : previous) {
                    auto& p = items_.at(id);
                    if (before == store_.effective_buffer(p)) continue;
                    try {
                        co_await supervisor_.stop(id);
                        launch(p);
                    } catch (const std::exception&) {
                        failure(std::current_exception(), id);
                        result.status = 503;
                    }
                }
            }
        }
        co_return result;
    }
    if (path.starts_with("/api/mode/")) {
        if (method != "POST") co_return AudioResponse{405};
        if (path == "/api/mode/promote") {
            if (!body.empty()) co_return AudioResponse{400};
            if (active_) co_return AudioResponse{409};
            co_await asio::co_spawn(worker_, change_mode(true, false), use_awaitable);
            co_await supervisor_.stop("basic");
            active_ = true;
            phases_.clear();
            co_await restore();
        } else if (path == "/api/mode/reset") {
            if (!active_) co_return AudioResponse{409};
            if (body.size() > body.count("archive")) co_return AudioResponse{400};
            bool archive = body.value("archive", true);
            for (auto& [id, p] : items_) {
                co_await supervisor_.stop(id);
                fs::remove(store_.conf(p));
            }
            if (events_) events_->close();
            stop_hid();
            debounce_.cancel();
            triggers_ready_ = false;
            trigger_error_.clear();
            co_await asio::co_spawn(relay_worker_, trigger_lifecycle(false), use_awaitable);
            co_await asio::co_spawn(worker_, change_mode(false, archive), use_awaitable);
            active_ = false;
            store_ = InstanceStore(store_.paths);
            items_.clear();
            phases_ = {"configuration", "listening"};
            if (!store_.paths.basic_conf.empty()) supervisor_.start(store_.paths.basic);
        } else co_return AudioResponse{404};
        co_return AudioResponse{200, {{"mode", active_ ? "advanced" : "basic"}}};
    }
    if (!active_) co_return AudioResponse{409};
    bool source = path.starts_with("/api/line-ins");
    std::string root = source ? "/api/line-ins" : "/api/players";
    bool create = path == root;
    if (create && method != "POST") co_return AudioResponse{405};
    auto tail = create ? "" : path.substr(root.size() + 1);
    auto slash = tail.find('/');
    auto id = create ? body.value("id", new_guid()) : tail.substr(0, slash);
    auto action = slash == tail.npos ? "" : tail.substr(slash + 1);
    if (!valid_id(id) || id == "formats" || id == "devices" || (create && id == "basic"))
        co_return AudioResponse{400};
    if (create && items_.contains(id)) co_return AudioResponse{409};
    if (!create && (!items_.contains(id) || items_.at(id).source != source))
        co_return AudioResponse{404};
    Instance p = create ? Instance{} : items_.at(id);
    if (create) {
        p.source = source;
        p.id = id;
        p.identity_guid = new_guid();
        p.name = text(body.at("name"));
        if (source) p.device = text(body.at("source"));
    }
    if (method == "DELETE" && action.empty()) {
        co_await supervisor_.stop(id);
        playback(id, false);
        auto next = items_;
        next.erase(id);
        store_.save(next, source);
        items_.swap(next);
        fs::remove(store_.conf(p));
        if (!p.legacy && !fs::is_symlink(store_.state(p).parent_path()))
            fs::remove_all(store_.state(p));
        co_return AudioResponse{200};
    }
    std::string command;
    if (source && !create && method != "PUT") {
        if (method != "POST" || action != "pair") co_return AudioResponse{405};
        command = "pair confirm";
    } else if (!create && method == "POST") {
        if (action == "pause") command = "pause";
        else if (action == "resume") command = "play";
        else if (action == "start" || action == "stop" || action == "restart") {
            p.enabled = action != "stop";
            if (action == "start" && supervisor_.managed(id)) co_return AudioResponse{409};
        } else co_return AudioResponse{404};
    } else if (method == "PUT" || create) {
        if (source && !create && !action.empty() && action != "signal_threshold")
            co_return AudioResponse{400};
        if (action == "volume")
            command = "player-vol " + std::to_string(number(body.at("volume"), 100));
        else if (action == "offset")
            command = "delay " + std::to_string(number(body.at("offset"), 5000));
        else if (action == "mute")
            command = body.at("muted").get<bool>() ? "player-mute on" : "player-mute off";
        else {
            for (auto& [key, value] : body.items()) {
                if (create && (key == "id" || (source && key == "source"))) continue;
                if (!action.empty() && key != (action == "auto-resume" ? "auto_resume" : action))
                    co_return AudioResponse{400};
                if ((key == "autostart" || key == "enabled") && action.empty()) {
                    if (!value.is_boolean() || (key == "autostart" && body.contains("enabled") &&
                                                body.at("enabled") != value))
                        co_return AudioResponse{400};
                    p.enabled = value.get<bool>();
                } else if (source && !create && key != "signal_threshold") co_return AudioResponse{400};
                else if (key == "name" && action.empty()) p.name = text(value);
                else if (key == "server" && action.empty()) {
                    if (value.is_null()) p.server.reset();
                    else p.server = text(value);
                } else if (key == "channel_map" && !source) {
                    if (value.is_null()) p.channel_map.reset();
                    else if (value.is_string()) p.channel_map = value.get<std::string>();
                    else co_return AudioResponse{400, {{"error", channel_map_error}}};
                } else if (key == "signal_threshold" && source) {
                    if (value.is_null()) p.signal_threshold.reset();
                    else if (value.is_number()) p.signal_threshold = value.get<double>();
                    else co_return AudioResponse{400, {{"error", signal_threshold_error}}};
                } else if (key == "buffer_ms" && !source) {
                    if (value.is_null()) p.buffer_ms.reset();
                    else {
                        int ms = number(value, 2000);
                        if (ms < 10) co_return AudioResponse{400};
                        p.buffer_ms = ms;
                    }
                } else if (key == "device" && !source) {
                    p.device = text(value);
                    p.format.clear();
                } else if (key == "auto_resume" && !source) p.auto_resume = value.get<bool>();
                else if (key != "format" || source) co_return AudioResponse{400};
            }
            if (body.empty()) co_return AudioResponse{400};
            try { validate_audio_options(p); }
            catch (const std::invalid_argument& e) {
                co_return AudioResponse{400, {{"error", e.what()}}};
            }
        }
    } else co_return AudioResponse{405};
    if (!command.empty()) {
        if (!supervisor_.managed(id)) co_return AudioResponse{409};
        co_await ControlSocket::send_command(store_.socket(p), command);
        co_return AudioResponse{200};
    }
    if ((p.enabled && action != "auto-resume") || body.contains("format")) {
        devices_ = co_await asio::co_spawn(worker_, inventory(false), use_awaitable);
        if (!devices_.audio.available) co_return AudioResponse{503};
        if (source && missing(devices_, p)) co_return AudioResponse{404};
        if (body.contains("format")) {
            auto sink = find_sink(devices_, p.device);
            if (!sink) co_return AudioResponse{409};
            p.format = ordered_formats(body.at("format"), catalog(devices_, *sink));
        }
    }
    if (!create) {
        p.paired = items_.at(id).paired;
        p.pairing_port = items_.at(id).pairing_port;
    }
    if (action != "auto-resume" || !p.auto_resume) p.resume_pending = false;
    auto next = items_;
    next[id] = p;
    try { store_.allocate(next); }
    catch (const std::invalid_argument&) { co_return AudioResponse{409}; }
    try {
        store_.prepare(p);
        store_.save(next, source);
        items_.swap(next);
        if (action != "auto-resume") {
            co_await supervisor_.stop(id);
            playback(id, false);
            launch(items_.at(id));
        }
    } catch (const std::exception&) {
        failure(std::current_exception(), id);
        co_return AudioResponse{503};
    }
    auto result = players(source);
    for (auto& entry : result)
        if (entry["id"] == id) co_return AudioResponse{create ? 201u : 200u, entry};
    co_return AudioResponse{404};
}

awaitable<AudioResponse> Advanced::request(std::string method, std::string path,
                                           std::string query, std::string body, bool authorized) try {
    authorized = store_.paths.ingress_only || (authorized && store_.paths.writable());
    if (method != "GET" && !authorized) co_return AudioResponse{403};
    if (path == "/api/triggers" || path.starts_with("/api/triggers/")) {
        if (!trigger_error_.empty()) co_return AudioResponse{503, {{"error", trigger_error_}}};
        if (method != "GET" && (!triggers_ready_ || busy_)) co_return AudioResponse{409};
        co_return co_await asio::co_spawn(relay_worker_,
            trigger_request(method, path, body, authorized), use_awaitable);
    }
    if (method != "GET") {
        if (!startup_error_.empty()) co_return AudioResponse{503, {{"error", startup_error_}}};
        if (busy_) co_return AudioResponse{409};
        auto parsed = body.empty() ? json::object() : json::parse(body);
        if (!parsed.is_object()) co_return AudioResponse{400};
        busy_ = true;
        AudioResponse result;
        try {
            result = co_await mutate(method, path, parsed);
        } catch (...) {
            release();
            throw;
        }
        release();
        co_return result;
    }
    if (path == "/api/settings" || path == "/api/mqtt")
        co_return co_await asio::co_spawn(worker_,
            settings_request(*logs_, store_.paths.config(), path), use_awaitable);
    if (path == "/api/players") co_return AudioResponse{200, players()};
    if (path == "/api/players/formats" || path == "/api/line-ins/devices") {
        auto current = co_await asio::co_spawn(worker_, inventory(false), use_awaitable);
        if (!current.audio.available) co_return AudioResponse{503};
        if (path == "/api/players/formats") {
            if (!query.starts_with("device=")) co_return AudioResponse{400};
            auto sink = find_sink(current, query.substr(7));
            if (!sink) co_return AudioResponse{404};
            co_return AudioResponse{200, catalog(current, *sink)};
        }
        auto inputs = json::array();
        for (auto& s : current.audio.sources) {
            if (s.monitor && query != "include_monitors=true" && query != "include_monitors=1") continue;
            inputs.push_back({{"name", s.name}, {"description", s.description}, {"monitor", s.monitor}});
        }
        co_return AudioResponse{200, inputs};
    }
    if (path == "/api/line-ins") {
        AudioResponse result{200, players(true)};
        if (!authorized) co_return result;
        for (auto& entry : result.body) {
            auto id = entry.at("id").get<std::string>();
            if (!items_.contains(id) || !entry["running"].get<bool>()) continue;
            try {
                auto status = co_await ControlSocket::query_status_kv(store_.socket(items_.at(id)));
                if (!status.pending_pin.empty() && items_.contains(id) &&
                    entry["identity_guid"] == items_.at(id).identity_guid) {
                    entry["pin"] = status.pending_pin;
                    result.no_store = true;
                }
            } catch (const ControlError&) {}
        }
        co_return result;
    }
    if (path.starts_with("/api/players/") && path.ends_with("/stats")) {
        auto entries = players();
        for (auto& entry : entries)
            if (path == "/api/players/" + entry.at("id").get<std::string>() + "/stats")
                co_return AudioResponse{200, entry};
    }
    co_return AudioResponse{404};
} catch (const json::exception&) {
    co_return AudioResponse{400};
} catch (const std::invalid_argument&) {
    co_return AudioResponse{400};
} catch (const ControlError& error) {
    co_return AudioResponse{error.kind == ControlError::rejected ? 409u : 503u};
} catch (const std::exception&) {
    failure(std::current_exception());
    co_return AudioResponse{503};
}
}
