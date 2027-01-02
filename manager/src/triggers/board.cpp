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

    void set(int channel, bool on, CommandWindow window) override {
        using namespace std::chrono;
        const auto url = channels_.at(channel - 1).at(on ? "webhook_on_url" : "webhook_off_url")
            .get<std::string>();
        if (url.empty()) return;
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> request(curl_easy_init(), curl_easy_cleanup);
        if (!request) throw std::runtime_error("Cannot initialize webhook");
        curl_easy_setopt(request.get(), CURLOPT_URL, url.c_str());
        curl_easy_setopt(request.get(), CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(request.get(), CURLOPT_NOSIGNAL, 1L);
        auto remaining = duration_cast<milliseconds>(window.deadline - Clock::now());
        if (remaining < 1ms) throw std::runtime_error("Webhook deadline expired");
        curl_easy_setopt(request.get(), CURLOPT_TIMEOUT_MS, long(std::min(remaining, 3000ms).count()));
        curl_easy_setopt(request.get(), CURLOPT_POSTFIELDS, "");
        curl_easy_setopt(request.get(), CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(request.get(), CURLOPT_WRITEFUNCTION,
            +[](char*, size_t size, size_t count, void*) { return size * count; });
        // A signal must interrupt even a webhook already waiting for a response.
        std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(), curl_multi_cleanup);
        if (!multi || curl_multi_add_handle(multi.get(), request.get()) != CURLM_OK)
            throw std::runtime_error("Cannot initialize webhook transfer");
        int running = 0;
        while (!window.cancel.stop_requested() &&
               curl_multi_perform(multi.get(), &running) == CURLM_OK && running) {
            if (curl_multi_poll(multi.get(), nullptr, 0, 50, nullptr) != CURLM_OK) break;
        }
        int pending{};
        auto* message = curl_multi_info_read(multi.get(), &pending);
        bool ok = message && message->msg == CURLMSG_DONE && message->data.result == CURLE_OK;
        curl_multi_remove_handle(multi.get(), request.get());
        if (!ok)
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
