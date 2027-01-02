#pragma once
#include "control_socket.h"
#include "log_store.h"
#include <boost/asio/signal_set.hpp>
#include <boost/asio/steady_timer.hpp>

namespace manager {
enum class RestartPolicy { ExitOnFailure, ExponentialBackoff };

struct CrashBackoff {
    std::chrono::seconds delay{5};
    std::chrono::seconds next(std::chrono::steady_clock::duration uptime);
};

class WatchBackoff {
public:
    using Clock = std::chrono::steady_clock;
    bool ready(Clock::time_point now) const { return now >= retry_; }
    void failed(Clock::time_point now, bool rejected);
private:
    Clock::time_point retry_{};
    std::chrono::seconds delay_{1};
};

struct ManagedProcessSpec {
    std::string id, name, executable = "/usr/bin/sendspin-cli";
    std::vector<std::string> args;
    std::map<std::string, std::string> env_overrides;
    std::filesystem::path control_socket, state_dir;
    RestartPolicy restart_policy = RestartPolicy::ExitOnFailure;
    std::optional<uid_t> uid;
    std::optional<gid_t> gid;
    std::vector<gid_t> supplementary_groups;
    std::string home;
    std::optional<uint16_t> port;
    bool redact_pairing_stderr{};
    std::function<void(const PlayerStatusKv&)> on_status;
};

// All operations, including callbacks, run on the manager's single io thread.
class ProcessSupervisor {
public:
    ProcessSupervisor(boost::asio::io_context& io, std::shared_ptr<LogStore> logs,
                      std::function<void(int)> done);
    ~ProcessSupervisor();
    void start(ManagedProcessSpec spec);
    boost::asio::awaitable<void> stop(std::string id);
    bool managed(const std::string& id) const { return children_.contains(id); }
    bool playing(const std::string& id) const;
    void stop_all();
    nlohmann::json players() const;
    nlohmann::json basic_summary() const;
    size_t size() const { return children_.size(); }
    void status_client(bool joined);

private:
    struct Child;
    void spawn(Child& child);
    void reap();
    void finished(Child& child);
    void poll(Child& child, std::chrono::milliseconds delay);
    void check_stopped();
    boost::asio::io_context& io_;
    std::shared_ptr<LogStore> logs_;
    std::function<void(int)> done_;
    boost::asio::signal_set signals_;
    boost::asio::steady_timer deadline_;
    std::map<std::string, std::shared_ptr<Child>> children_;
    size_t viewers_{};
    bool stopping_{};
    int result_{};
};
}
