#pragma once
#include <memory>
#include <nlohmann/json.hpp>

namespace manager::triggers {
struct IRelayBoard {
    virtual ~IRelayBoard() = default;
    virtual void set(int channel, bool on) = 0;
};

struct MockRelayBoard final : IRelayBoard {
    std::array<bool, 16> outputs{};
    void set(int channel, bool on) override { outputs.at(channel - 1) = on; }
};

bool valid_webhook(std::string_view url);
std::unique_ptr<IRelayBoard> open_board(const nlohmann::json& board, bool mock);
nlohmann::json discover(bool mock);
}
