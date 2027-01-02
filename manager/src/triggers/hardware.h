#pragma once
#include "board.h"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace manager::triggers {
struct FtdiError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
nlohmann::json discover_hardware();
nlohmann::json identify_serial(const std::string& id, bool mock);
std::unique_ptr<IRelayBoard> open_hardware(const nlohmann::json& board);

namespace protocol {
uint8_t ftdi_mask(int channels, int channel);
std::string modbus_write(int channel, bool on);
std::optional<uint16_t> modbus_status(std::string_view reply);
std::array<uint8_t, 4> lcus_frame(int channel, uint8_t op);
int lcus_channels(std::string_view reply, uint16_t& levels);
}
}
