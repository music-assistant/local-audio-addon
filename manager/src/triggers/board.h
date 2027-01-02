#pragma once
#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <stop_token>

namespace manager::triggers {
using Clock = std::chrono::steady_clock;
struct CommandWindow {
    Clock::time_point deadline = Clock::time_point::max();
    std::stop_token cancel;
};

struct IRelayBoard {
    virtual ~IRelayBoard() = default;
    // Logical levels at open, one bit per channel. Webhooks have no readback.
    virtual uint16_t initial_levels() { return 0; }
    virtual void set(int channel, bool on, CommandWindow window = {}) = 0;
};

struct MockRelayBoard final : IRelayBoard {
    std::array<bool, 16> outputs{};
    void set(int channel, bool on, CommandWindow = {}) override { outputs.at(channel - 1) = on; }
};

bool valid_webhook(std::string_view url);
std::unique_ptr<IRelayBoard> open_board(const nlohmann::json& board, bool mock);
nlohmann::json discover(bool mock);
}
