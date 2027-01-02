#pragma once
#include "audio_api.h"
#include "board.h"
#include "log_store.h"
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <set>

namespace manager::triggers {
struct Channel {
    bool power{}, active{}, forced{};
    Clock::time_point due = Clock::time_point::max();
    std::optional<int64_t> scheduled_off;
    std::optional<bool> retry;
    std::chrono::seconds backoff{1};
    void update(const nlohmann::json& config, const std::set<std::string>& playing,
                Clock::time_point now, bool release = false);
};

// All engine state and board handles belong to one blocking worker.
class Engine {
    using Json = nlohmann::json;
    struct Board {
        std::string id;
        std::shared_ptr<LogStore> logs;
        std::stop_token cancel;
        std::unique_ptr<IRelayBoard> driver;
        std::vector<Channel> channels;
        bool set(size_t index, bool on);
        bool behavior(const std::string& mode);
    };
    std::filesystem::path path_;
    bool mock_;
    using Factory = std::function<std::unique_ptr<IRelayBoard>(const Json&, bool)>;
    Factory open_;
    std::shared_ptr<LogStore> logs_;
    std::function<void(Json)> publish_;
    Json config_ = {{"enabled", false}, {"boards", Json::array()}};
    std::map<std::string, Board> boards_;
    std::map<std::string, std::string> players_;
    boost::asio::steady_timer timer_;
    std::stop_source stopping_;
    void connect(const Json& config);
    void refresh();
    void save(Json next);
    Json snapshot(bool private_fields) const;
public:
    Engine(boost::asio::thread_pool&, std::filesystem::path, bool mock, std::function<void(Json)>,
           Factory factory = open_board, std::shared_ptr<LogStore> logs = {});
    void start();
    bool interrupt() { return stopping_.request_stop(); }
    void shutdown(Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(1750));
    void playback(std::string id, std::string sink, bool playing);
    void remove_sink(const std::string& name);
    AudioResponse request(std::string_view method, std::string_view path, const Json& body,
                          bool ingress);
};
}
