#include "mqtt_bridge.h"
#include "atomic_yaml.h"
#include "instances.h"
#include "settings.h"
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <charconv>
#include <condition_variable>
#include <fstream>
#include <mosquitto.h>
#include <thread>

namespace manager {
using nlohmann::json;
using namespace std::chrono_literals;
namespace asio = boost::asio;

void RetainedPublishCache::update(Publications next,
        const std::function<int(const std::string&, const std::string&)>& publish) {
    for (auto& [topic, entry] : sent_) {
        if (!next.contains(topic) && !entry.deletion_mid)
            entry.deletion_mid = publish(topic, "");
    }
    for (auto& [topic, value] : next) {
        auto old = sent_.find(topic);
        if (old != sent_.end() && !old->second.deletion_mid && old->second.payload == value) continue;
        if (publish(topic, value)) sent_[topic] = {std::move(value)};
    }
}

void RetainedPublishCache::invalidate() {
    // The broker may have lost its state, or retained devices removed while offline.
    for (auto& [topic, entry] : sent_) entry = {};
}

void RetainedPublishCache::acknowledge(int mid) {
    std::erase_if(sent_, [mid](const auto& item) { return item.second.deletion_mid == mid; });
}

std::optional<MqttCommand> Discovery::command(const std::string& topic, std::string_view payload) const {
    auto it = routes.find(topic);
    if (it == routes.end()) return {};
    auto& path = it->second;
    if (path.ends_with("/restart") && payload == "PRESS")
        return MqttCommand{"POST", path, json::object()};
    if (path.ends_with("/override") && (payload == "ON" || payload == "OFF"))
        return MqttCommand{"PUT", path, {{"enabled", payload == "ON"}}};
    if (path.ends_with("/offset")) {
        // Home Assistant numbers may be serialized as integral floats.
        if (payload.ends_with(".0")) payload.remove_suffix(2);
        if (payload.empty()) return {};
        int value;
        auto end = payload.data() + payload.size();
        auto [ptr, ec] = std::from_chars(payload.data(), end, value);
        if (ec == std::errc{} && ptr == end && value >= 0 && value <= 5000)
            return MqttCommand{"PUT", path, {{"offset", value}}};
    }
    return {};
}

std::string mqtt_installation(const std::filesystem::path& data) {
    // Keep the installation identity outside advanced/ so a mode reset preserves it.
    auto file = data / "mqtt-installation-id";
    auto status = std::filesystem::symlink_status(file);
    if (!std::filesystem::exists(status)) {
        auto id = new_guid();
        AtomicYaml::write_text(file, id + "\n", 0600);
        return id;
    }
    std::string id;
    if (!std::filesystem::is_regular_file(status) || !std::getline(std::ifstream(file), id) || !valid_id(id))
        throw std::runtime_error("Invalid MQTT installation id");
    return id;
}

Discovery discover(const MqttTopics& topics, const json& status, const json& players) {
    Discovery result;
    const bool controls = status.at("ingress_only").get<bool>() && status.at("mode") == "advanced";
    auto device = [&](const std::string& id, const std::string& name, json state,
                      const std::string& route = "") {
        auto identifier = topics.installation + "_" + id;
        auto root = topics.root() + "/" + id;
        auto& retained = result.retained;
        json components = json::object();
        auto add = [&](std::string key, std::string platform) {
            auto uid = id + "_" + key;
            auto label = key;
            std::replace(label.begin(), label.end(), '_', ' ');
            label[0] = std::toupper(label[0]);
            json component{{"platform", platform}, {"name", label}, {"unique_id", identifier + "_" + key}};
            if (platform != "button") {
                component["state_topic"] = root + "/state";
                component["value_template"] = "{{ value_json." + key + " }}";
            }
            if (platform == "button" || platform == "number" || platform == "switch") {
                auto topic = root + "/" + key + "/set";
                component["command_topic"] = topic;
                result.routes[topic] = route + "/" + key;
            }
            if (platform == "number")
                component.update({{"min", 0}, {"max", 5000}, {"step", 1}, {"unit_of_measurement", "ms"}});
            components[uid] = std::move(component);
        };
        if (!controls) {
            state.erase("offset");
            state.erase("override");
        }
        for (auto& [key, value] : state.items()) {
            if (key == "clock_synced" || key == "reconnect_pending" || value.is_boolean()) {
                add(key, key == "override" ? "switch" : "binary_sensor");
                if (value.is_boolean()) value = value.get<bool>() ? "ON" : "OFF";
            } else add(key, key == "offset" ? "number" : "sensor");
        }
        if (state.contains("offset")) add("restart", "button");
        json config{{"device", {{"identifiers", json::array({identifier})}, {"name", name}}},
                    {"origin", {{"name", "Local Audio"}, {"sw_version", MANAGER_VERSION}}},
                    {"availability_topic", topics.availability()}, {"components", components}};
        retained[topics.prefix + "/device/" + identifier + "/config"] =
            config.dump(-1, ' ', false, json::error_handler_t::replace);
        retained[root + "/state"] = state.dump(-1, ' ', false, json::error_handler_t::replace);
    };
    std::string env = status.at("ingress_only").get<bool>() ? "addon" : "standalone";
    device("mra_bridge_" + env, "Local Audio",
           {{"ready", status.at("ready")}, {"version", MANAGER_VERSION}, {"player_count", players.size()},
            {"audio_backend", status.at("mock_hardware").get<bool>() ? "mock" : "pulse"},
            {"environment", env}});
    for (auto& player : players) {
        auto id = player.at("id").get<std::string>();
        auto raw = player.value("raw", std::map<std::string, std::string>{});
        // Not all CLI versions report clock and reconnect telemetry.
        auto flag = [&](const std::string& key) -> json {
            if (!raw.contains(key)) return nullptr;
            return raw[key] == "1" || raw[key] == "true";
        };
        device("mra_player_" + id, player.value("name", id),
               {{"state", player.value("state", "Stopped")}, {"server", player.value("server_name", "")},
                {"clock_synced", flag("clock_synced")}, {"reconnect_pending", flag("reconnect_pending")},
                {"reconnect_attempts", raw.contains("reconnect_attempts") ? json(raw["reconnect_attempts"]) : json(nullptr)},
                {"offset", player.value("output_delay_ms", json(nullptr))}}, "/api/players/" + id);
    }
    for (auto& board : status.at("triggers").at("boards")) {
        auto id = board.at("id").get<std::string>();
        auto slug = id;
        std::replace(slug.begin(), slug.end(), ':', '_');
        int index = 0;
        for (auto& channel : board.at("channels")) {
            auto ch = std::to_string(++index);
            device("mra_amp_" + slug + "_" + ch, board.value("name", id) + " " + ch,
                   {{"power", channel.at("power")}, {"scheduled_off", channel.at("scheduled_off_time")},
                    {"board_connected", board.at("connected")}, {"override", channel.at("override")}},
                   "/api/triggers/boards/" + id + "/" + ch);
        }
    }
    return result;
}

struct MqttBridge::Session : std::enable_shared_from_this<Session> {
    MqttBridge& owner;
    asio::io_context& io;
    std::shared_ptr<std::atomic_bool> resolving;
    std::shared_ptr<std::mutex> posting = std::make_shared<std::mutex>();
    asio::steady_timer timer;
    Snapshot snapshot;
    Dispatch dispatch;
    std::string host;
    MqttTopics topics;
    std::string availability;
    int port;
    json status;
    RetainedPublishCache cache;
    Discovery discovery;
    std::shared_ptr<mosquitto> client;
    std::chrono::seconds retry{1};
    bool started{}, retiring{};
    std::mutex mutex;
    std::condition_variable ack;
    int offline_mid{};

    Session(MqttBridge& bridge, const json& config, std::string installation)
        : owner(bridge), io(bridge.io_), resolving(bridge.resolving_), timer(io), snapshot(bridge.snapshot_),
          dispatch(bridge.dispatch_), host(config.at("host")),
          topics{config.at("discovery_prefix"), config.at("base_topic"), std::move(installation)},
          availability(topics.availability()),
          port(config.at("port")), status{{"status", "connecting"}, {"broker", host + ":" + std::to_string(port)}} {
        static const int init = mosquitto_lib_init();
        if (init) throw std::runtime_error("MQTT init failed");
        client.reset(mosquitto_new(nullptr, true, this), mosquitto_destroy);
        auto m = client.get();
        auto username = config.at("username").get<std::string>();
        auto password = config.at("password").get<std::string>();
        if (!m || mosquitto_will_set(m, availability.c_str(), 7, "offline", 1, true) ||
            mosquitto_reconnect_delay_set(m, 1, 30, true) ||
            (!username.empty() && mosquitto_username_pw_set(m, username.c_str(), password.c_str())) ||
            (config.at("use_tls").get<bool>() &&
             mosquitto_tls_set(m, "/etc/ssl/certs/ca-certificates.crt", nullptr, nullptr, nullptr, nullptr)))
            throw std::runtime_error("MQTT setup failed");
    }

    void callbacks() {
        auto m = client.get();
        mosquitto_connect_callback_set(m, [](auto*, void* ctx, int rc) {
            static_cast<Session*>(ctx)->post([rc](Session& s) {
                if (rc) s.error("Broker refused connection");
                else s.connected();
            });
        });
        mosquitto_disconnect_callback_set(m, [](auto*, void* ctx, int rc) {
            if (rc) static_cast<Session*>(ctx)->post([](Session& s) { s.error("Broker disconnected"); });
        });
        mosquitto_message_callback_set(m, [](auto*, void* ctx, const mosquitto_message* msg) {
            if (msg->retain || msg->payloadlen <= 0 || msg->payloadlen > 16) return;
            static_cast<Session*>(ctx)->post([topic = std::string(msg->topic),
                    body = std::string(static_cast<char*>(msg->payload), msg->payloadlen)](Session& s) {
                if (auto cmd = s.discovery.command(topic, body)) s.dispatch(std::move(*cmd));
            });
        });
        mosquitto_publish_callback_set(m, [](auto*, void* ctx, int mid) {
            auto& s = *static_cast<Session*>(ctx);
            std::lock_guard lock(s.mutex);
            if (mid == s.offline_mid) {
                s.offline_mid = 0;
                s.ack.notify_one();
            } else s.post([mid](Session& current) {
                current.cache.acknowledge(mid);
                if (current.retiring && current.cache.empty())
                    current.owner.retiring_.erase(current.status.at("broker").get<std::string>());
            });
        });
    }

    // libmosquitto callbacks run on its network thread. A reload invalidates queued work.
    void post(std::function<void(Session&)> fn) {
        asio::post(io, [weak = weak_from_this(), fn = std::move(fn)] {
            if (auto self = weak.lock()) fn(*self);
        });
    }

    void reconnect() {
        timer.expires_after(retry);
        retry = std::min(30s, retry * 2);
        timer.async_wait([weak = weak_from_this()](auto ec) {
            if (auto self = weak.lock(); self && !ec) self->connect();
        });
    }

    void connect() {
        // connect_async still does blocking DNS. Limit this to one lookup across reloads,
        // without delaying audio work or waiting for the resolver during SIGTERM.
        if (resolving->exchange(true)) return reconnect();
        std::thread([weak = weak_from_this(), client = client, host = host, port = port,
                     resolving = resolving, posting = posting, &io = io] {
            int rc = mosquitto_connect_async(client.get(), host.c_str(), port, 30);
            resolving->store(false);
            std::lock_guard lock(*posting);
            if (weak.expired()) return;
            asio::post(io, [weak, rc] {
                auto s = weak.lock();
                if (!s) return;
                if (!rc) s->callbacks();
                if (!rc && !mosquitto_loop_start(s->client.get())) {
                    s->started = true;
                    return;
                }
                s->error("Cannot connect to broker");
                s->reconnect();
            });
        }).detach();
    }

    void error(const char* message) {
        timer.cancel();
        status["status"] = "error";
        status["error"] = message;
    }

    int publish(const std::string& topic, const std::string& value) {
        int mid{};
        if (mosquitto_publish(client.get(), &mid, topic.c_str(), value.size(), value.data(), 1, true))
            return 0;
        return mid;
    }

    void connected() {
        status["status"] = "connected";
        status.erase("error");
        cache.invalidate();
        if (!retiring) {
            mosquitto_subscribe(client.get(), nullptr, (topics.root() + "/+/+/set").c_str(), 1);
            publish(availability, "online");
        }
        refresh();
    }

    void refresh() {
        discovery = retiring ? Discovery{} : snapshot(topics);
        cache.update(std::move(discovery.retained), [this](auto& t, auto& v) { return publish(t, v); });
        timer.expires_after(1s);
        timer.async_wait([weak = weak_from_this()](auto ec) {
            if (auto self = weak.lock(); self && !ec) self->refresh();
        });
    }

    ~Session() {
        if (!started) {
            // Complete any in-flight post before the owning io_context can be destroyed.
            std::lock_guard lock(*posting);
            return;
        }
        if (status["status"] == "connected") {
            std::unique_lock lock(mutex);
            if (!mosquitto_publish(client.get(), &offline_mid, availability.c_str(), 7, "offline", 1, true))
                ack.wait_for(lock, 150ms, [this] { return !offline_mid; });
        }
        mosquitto_disconnect(client.get());
        mosquitto_loop_stop(client.get(), true);
    }
};

MqttBridge::MqttBridge(asio::io_context& io, Snapshot snapshot, Dispatch dispatch)
    : io_(io), snapshot_(std::move(snapshot)), dispatch_(std::move(dispatch)) {}

void MqttBridge::reload(const std::filesystem::path& file) {
    invalid_ = false;
    std::shared_ptr<Session> next;
    try {
        auto config = mqtt_config(file);
        if (config.at("enabled").get<bool>())
            next = std::make_shared<Session>(*this, config, mqtt_installation(file.parent_path().parent_path()));
    } catch (const std::exception&) {
        invalid_ = true;
    }
    if (session_) {
        if (!session_->cache.empty()) {
            auto broker = session_->status.at("broker").get<std::string>();
            retiring_[broker] = std::move(session_);
        } else session_.reset();
    }
    // Transfer ownership on the same broker so a late tombstone cannot erase a new config.
    if (next) {
        auto old = retiring_.extract(next->status.at("broker").get<std::string>());
        if (old) next->cache = std::move(old.mapped()->cache);
    }
    for (auto& [broker, old] : retiring_) {
        if (old->retiring) continue;
        old->retiring = true;
        old->discovery = {};
        if (old->status["status"] == "connected") old->refresh();
    }
    session_ = std::move(next);
    if (session_) session_->connect();
}

void MqttBridge::stop() {
    retiring_.clear();
    session_.reset();
    invalid_ = false;
}

json MqttBridge::status() const {
    if (invalid_) return {{"status", "error"}, {"error", "Invalid MQTT configuration"}};
    if (session_) return session_->status;
    return {{"status", "disabled"}};
}
}
