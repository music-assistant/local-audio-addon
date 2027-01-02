#pragma once
#include "instances.h"
#include "hid_buttons.h"
#include "mqtt_bridge.h"
#include "trigger_events.h"
#include "triggers/engine.h"

namespace manager {
class Advanced {
public:
    Advanced(boost::asio::io_context&, const ConfigPaths&, ProcessSupervisor&,
             boost::asio::thread_pool&, std::optional<AudioApi>&, std::shared_ptr<LogStore>,
             HidButtons::Open mock_input = {});
    ~Advanced();
    void shutdown_triggers();
    void start(std::function<void()> progress);
    void changed(bool hardware = false);
    void enqueue_mqtt(MqttCommand command);
    void on_trigger(TriggerEvents::Callback callback) { trigger_ = std::move(callback); }
    boost::asio::awaitable<AudioResponse> request(std::string method, std::string path,
                                                 std::string query, std::string body, bool authorized = false);
    nlohmann::json startup() const { return phases_; }
    nlohmann::json players(bool sources = false) const;
    const nlohmann::json& trigger_state() const { return trigger_state_; }
    bool triggers_ready() const { return triggers_ready_; }
    const std::string& trigger_error() const { return trigger_error_; }
    boost::asio::awaitable<void> remove_sink(std::string name);
    std::string_view mode() const {
        if (!startup_error_.empty()) return "error";
        return active_ ? "advanced" : "basic";
    }
    const std::string& startup_error() const { return startup_error_; }
    size_t player_count() const;
private:
    boost::asio::awaitable<Inventory> inventory(bool boot, bool hardware = false);
    boost::asio::awaitable<void> change_mode(bool promote, bool archive);
    boost::asio::awaitable<void> restore();
    boost::asio::awaitable<void> reconcile();
    boost::asio::awaitable<AudioResponse> mutate(std::string method, std::string path,
                                                const nlohmann::json& body);
    void launch(Instance&);
    void playback(const std::string& id, bool playing);
    void sync_hid();
    void stop_hid();
    std::filesystem::path hid_target(const std::string& key) const;
    boost::asio::awaitable<void> trigger_lifecycle(bool start);
    boost::asio::awaitable<void> start_triggers();
    boost::asio::awaitable<AudioResponse> trigger_request(std::string method, std::string path,
                                                         std::string body, bool ingress);
    void status(const std::string& id, const PlayerStatusKv&);
    void release();
    void start_mqtt_queue();
    boost::asio::awaitable<void> drain_mqtt_queue();
    void failure(std::exception_ptr error, const std::string& id = "manager");
    void phase(std::string name);
    boost::asio::io_context& io_;
    InstanceStore store_;
    ProcessSupervisor& supervisor_;
    boost::asio::thread_pool& worker_;
    std::optional<AudioApi>& audio_;
    std::shared_ptr<LogStore> logs_;
    Instances items_;
    Inventory devices_;
    struct Input {
        Properties identifiers;
        std::shared_ptr<HidButtons> listener;
    };
    std::map<std::string, Input> hid_;
    HidButtons::Open mock_input_;
    std::vector<std::string> phases_{"configuration", "listening"};
    boost::asio::steady_timer debounce_{io_};
    bool active_{}, busy_{}, dirty_{}, hardware_changed_{}, boot_pending_{};
    std::deque<MqttCommand> mqtt_queue_;
    bool draining_mqtt_{};
    std::string startup_error_;
    std::shared_ptr<TriggerEvents> events_;
    TriggerEvents::Callback trigger_;
    std::function<void()> progress_;
    boost::asio::thread_pool relay_worker_{1};
    triggers::Engine relays_;
    nlohmann::json trigger_state_ = {{"enabled", false}, {"boards", nlohmann::json::array()}};
    bool triggers_ready_{};
    std::string trigger_error_;
};
}
