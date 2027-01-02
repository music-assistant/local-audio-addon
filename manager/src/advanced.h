#pragma once
#include "instances.h"
#include "trigger_events.h"

namespace manager {
class Advanced {
public:
    Advanced(boost::asio::io_context&, const ConfigPaths&, ProcessSupervisor&,
             boost::asio::thread_pool&, std::optional<AudioApi>&, std::shared_ptr<LogStore>);
    ~Advanced();
    void start(std::function<void()> progress);
    void changed(bool hardware = false);
    void on_trigger(TriggerEvents::Callback callback) { trigger_ = std::move(callback); }
    boost::asio::awaitable<AudioResponse> request(std::string method, std::string path,
                                                 std::string query, std::string body);
    nlohmann::json startup() const { return phases_; }
    nlohmann::json players(bool sources = false) const;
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
    void status(const std::string& id, const PlayerStatusKv&);
    void release();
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
    std::vector<std::string> phases_{"configuration", "listening"};
    boost::asio::steady_timer debounce_{io_};
    bool active_{}, busy_{}, dirty_{}, hardware_changed_{}, boot_pending_{};
    std::string startup_error_;
    std::shared_ptr<TriggerEvents> events_;
    TriggerEvents::Callback trigger_;
    std::function<void()> progress_;
};
}
