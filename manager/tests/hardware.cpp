#include "triggers/hardware.h"
#include <catch2/catch_test_macros.hpp>

using namespace manager::triggers::protocol;

TEST_CASE("Denkovi Ro4 skips alternate pins while Ro8 uses all eight") {
    CHECK(ftdi_mask(4, 1) == 0x02);
    CHECK(ftdi_mask(4, 2) == 0x08);
    CHECK(ftdi_mask(4, 3) == 0x20);
    CHECK(ftdi_mask(4, 4) == 0x80);
    CHECK(ftdi_mask(8, 1) == 0x01);
    CHECK(ftdi_mask(8, 4) == 0x08);
    CHECK(ftdi_mask(8, 8) == 0x80);
    CHECK_THROWS_AS(ftdi_mask(4, 5), std::invalid_argument);
    CHECK_THROWS_AS(ftdi_mask(8, 0), std::invalid_argument);
}

TEST_CASE("Modbus ASCII writes use zero-based coils and two's complement LRC") {
    CHECK(modbus_write(1, true) == ":FE050000FF00FE\r\n");
    CHECK(modbus_write(16, false) == ":FE05000F0000EE\r\n");
    CHECK_THROWS_AS(modbus_write(17, true), std::invalid_argument);
    CHECK(modbus_status(":FE0102FFFF01\r\n"));
    CHECK(modbus_status(":FE010201807E\r\n") == 0x8001);
    CHECK(modbus_status(":FE01020000FF\r\n") == 0);
    CHECK_FALSE(modbus_status(":FE0102FFFF00\r\n"));
    CHECK_FALSE(modbus_status(":FE0100000010F1\r\n"));
}

TEST_CASE("LCUS frames use one-based channels and an additive checksum") {
    CHECK(lcus_frame(1, true) == std::array<uint8_t, 4>{0xa0, 1, 1, 0xa2});
    CHECK(lcus_frame(8, false) == std::array<uint8_t, 4>{0xa0, 8, 0, 0xa8});
    CHECK_THROWS_AS(lcus_frame(0, false), std::invalid_argument);
}

TEST_CASE("LCUS probe requires a complete sequence of channel status lines") {
    uint16_t levels{};
    CHECK(lcus_channels("CH1:ON\r\nCH2:OFF\r\nCH3:ON\r\nCH4:OFF\r\n", levels) == 4);
    CHECK(levels == 5);
    CHECK(lcus_channels("CH1:ON\r\nCH3:OFF\r\n", levels) == 0);
    CHECK(lcus_channels("CH1:ON\r\nCH2:O", levels) == 0);
    CHECK(lcus_channels("\xff", levels) == 0);
    CHECK(lcus_channels("", levels) == 0);
}
