#pragma once
#include <atomic>
#include <boost/asio/io_context.hpp>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>

namespace manager {
using Publications = std::map<std::string, std::string>;

class RetainedPublishCache {
    Publications sent_;
public:
    void update(Publications next,
                const std::function<bool(const std::string&, const std::string&)>& publish);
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

Discovery discover(const std::string& prefix, const std::string& base,
                   const nlohmann::json& status, const nlohmann::json& players);

class MqttBridge {
public:
    using Snapshot = std::function<Discovery(const std::string&, const std::string&)>;
    using Dispatch = std::function<void(MqttCommand)>;
    MqttBridge(boost::asio::io_context&, Snapshot, Dispatch);
    void reload(const std::filesystem::path& file);
    void stop();
    nlohmann::json status() const;
private:
    struct Session;
    boost::asio::io_context& io_;
    std::shared_ptr<std::atomic_bool> resolving_ = std::make_shared<std::atomic_bool>(false);
    Snapshot snapshot_;
    Dispatch dispatch_;
    std::shared_ptr<Session> session_;
    bool invalid_{};
};
}
