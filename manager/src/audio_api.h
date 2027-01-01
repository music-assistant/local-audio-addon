#pragma once
#include "device_store.h"
#include <nlohmann/json.hpp>

namespace manager {
struct AudioResponse {
    unsigned status;
    nlohmann::json body = nlohmann::json::object();
};
class AudioApi {
    DeviceStore store_;
    std::unique_ptr<IAudioBackend> backend_;
    std::function<void()> changed_;
    bool mock_;
    AudioResponse list(bool cards);
    AudioResponse update(bool cards, std::string_view key, std::string_view action,
                         const nlohmann::json& body);
public:
    AudioApi(boost::asio::io_context& io, std::shared_ptr<LogStore> logs,
             std::filesystem::path dir, bool mock, std::function<void()> changed);
    AudioResponse request(std::string_view method, std::string_view path, std::string_view body);
};
}
