#include "board.h"
#include "hardware.h"
#include <curl/curl.h>

namespace manager::triggers {
using nlohmann::json;

bool valid_webhook(std::string_view url) {
    return url.empty() || url.starts_with("http://") || url.starts_with("https://");
}

class VirtualRelayBoard final : public IRelayBoard {
    json channels_;
public:
    explicit VirtualRelayBoard(const json& board) : channels_(board.at("channels")) {}

    void set(int channel, bool on) override {
        const auto url = channels_.at(channel - 1).at(on ? "webhook_on_url" : "webhook_off_url")
            .get<std::string>();
        if (url.empty()) return;
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> request(curl_easy_init(), curl_easy_cleanup);
        if (!request) throw std::runtime_error("Cannot initialize webhook");
        curl_easy_setopt(request.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(request.get(), CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(request.get(), CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(request.get(), CURLOPT_TIMEOUT_MS, 3000L);
        curl_easy_setopt(request.get(), CURLOPT_POSTFIELDS, "");
        curl_easy_setopt(request.get(), CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(request.get(), CURLOPT_WRITEFUNCTION,
            +[](char*, size_t size, size_t count, void*) { return size * count; });
        if (curl_easy_perform(request.get()) != CURLE_OK)
            throw std::runtime_error("Webhook failed");
    }
};

std::unique_ptr<IRelayBoard> open_board(const json& board, bool mock) {
    if (mock) return std::make_unique<MockRelayBoard>();
    if (board.at("type") == "virtual") return std::make_unique<VirtualRelayBoard>(board);
    return open_hardware(board);
}

json discover(bool mock) {
    if (!mock) return discover_hardware();
    return json::array({
        {{"id", "FTDI:00000001"}, {"type", "ftdi"}, {"name", "Mock Ro8"},
         {"channel_count", 8}, {"is_port_based", true}},
        {{"id", "GPIO:00000001"}, {"type", "gpio"}, {"name", "Mock GPIO"},
         {"channel_count", 16}, {"is_port_based", false}},
        {{"id", "CH340:00000002"}, {"type", "ch340"}, {"name", "Mock CH340 /dev/ttyUSB0"},
         {"channel_count", 0}, {"is_port_based", true}}
    });
}
}
