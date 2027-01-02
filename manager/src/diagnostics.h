#pragma once
#include "audio_api.h"
#include "config_paths.h"
#include <boost/asio/awaitable.hpp>

namespace manager {
boost::asio::awaitable<std::string> download_logs(std::shared_ptr<LogStore> logs);

struct Diagnostics {
    static constexpr std::array phases{"Versions and build", "Uptime", "Host", "PulseAudio",
        "USB", "Home Assistant environment", "Players and stats", "Devices, cards and sinks",
        "Triggers", "Redacted configuration"};
    nlohmann::json players;
    int64_t uptime;
    AudioSnapshot audio;
    nlohmann::json bundle;
    nlohmann::json triggers;
    boost::asio::awaitable<std::string> collect(size_t phase, const ConfigPaths&, std::optional<AudioApi>&);
};
}
