#pragma once
#include "device_store.h"
#include <nlohmann/json.hpp>

namespace manager {
struct AudioResponse {
    unsigned status;
    nlohmann::json body = nlohmann::json::object();
};
class AudioApi {
    std::filesystem::path config_;
    DeviceStore store_;
    std::shared_ptr<LogStore> logs_;
    std::unique_ptr<IAudioBackend> backend_;
    std::function<void()> changed_;
    bool mock_;
    bool boot_mute_pending_ = true;
    bool apply_card_limit(const AudioSnapshot& audio, uint32_t card, int limit);
    AudioResponse list(bool cards);
    AudioResponse update(bool cards, std::string_view key, std::string_view action,
                         const nlohmann::json& body);
public:
    AudioApi(std::filesystem::path config, std::unique_ptr<IAudioBackend> backend,
             bool mock, std::function<void()> changed, std::shared_ptr<LogStore> logs);
    void apply_saved_settings();
    AudioResponse request(std::string_view method, std::string_view path, std::string_view body);
};
}
