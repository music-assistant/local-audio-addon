#pragma once
#include <atomic>
#include <boost/asio/io_context.hpp>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <thread>

namespace manager {
using Publications = std::map<std::string, std::string>;

class RetainedPublishCache {
    struct Entry {
        std::string payload;
        int deletion_mid{};
    };
    std::map<std::string, Entry> sent_;
public:
    // A successful QoS 1 publish returns its positive message id; zero means retry.
    void update(Publications next,
                const std::function<int(const std::string&, const std::string&)>& publish);
    void invalidate();
    void acknowledge(int mid);
    bool empty() const { return sent_.empty(); }
};

struct MqttCommand {
    std::string method, path;
    nlohmann::json body;
};

struct Discovery {
    Publications retained;
    std::map<std::string, std::string> routes;
    std::optional<MqttCommand> command(const std::string& topic, std::string_view payload) const;
};

std::string mqtt_installation(const std::filesystem::path& data);

struct MqttTopics {
    std::string prefix, base, installation;
    std::string root() const { return base + "/" + installation; }
    std::string availability() const { return root() + "/bridge/availability"; }
};

Discovery discover(const MqttTopics&, const nlohmann::json& status, const nlohmann::json& players);

class MqttBridge {
public:
    using Snapshot = std::function<Discovery(const MqttTopics&)>;
    using Dispatch = std::function<void(MqttCommand)>;
    MqttBridge(boost::asio::io_context&, Snapshot, Dispatch);
    void reload(const std::filesystem::path& file);
    void stop();
    nlohmann::json status() const;
private:
    struct Session;
    boost::asio::io_context& io_;
    std::atomic_bool resolving_{};
    // Outlive replaced sessions, but join before the io_context and TLS runtime go away.
    std::jthread connector_;
    Snapshot snapshot_;
    Dispatch dispatch_;
    std::shared_ptr<Session> session_;
    std::map<std::string, std::shared_ptr<Session>> retiring_;
    bool invalid_{};
};
}
