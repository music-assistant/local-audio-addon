#include "audio_api.h"
#include "hid_buttons.h"
#include "log_store.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>

using namespace manager;
namespace asio = boost::asio;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
struct HidFixture {
    char name[32] = "manager-hid-XXXXXX";
    fs::path dir = mkdtemp(name);
    ~HidFixture() { fs::remove_all(dir); }
};

input_event key(unsigned short code, int value = 1) {
    input_event event{};
    event.type = EV_KEY;
    event.code = code;
    event.value = value;
    return event;
}
}

TEST_CASE("HID key presses change the individual player, not the group") {
    PlayerStatusKv status;
    REQUIRE(hid_command(key(KEY_VOLUMEUP), status).empty());
    status.player_volume = 98;
    REQUIRE(hid_command(key(KEY_VOLUMEUP), status) == "player-vol 100");
    REQUIRE(hid_command(key(KEY_VOLUMEDOWN, 2), status) == "player-vol 93");
    status.player_volume = 3;
    REQUIRE(hid_command(key(KEY_VOLUMEDOWN), status) == "player-vol 0");
    REQUIRE(hid_command(key(KEY_MUTE), status) == "player-mute on");
    status.player_muted = true;
    REQUIRE(hid_command(key(KEY_MUTE), status) == "player-mute off");
    REQUIRE(hid_command(key(KEY_MUTE, 2), status).empty());
    REQUIRE(hid_command(key(KEY_VOLUMEUP, 0), status).empty());
    REQUIRE(hid_command(key(KEY_PLAYPAUSE), status).empty());
    auto event = key(KEY_VOLUMEUP);
    event.type = EV_REL;
    REQUIRE(hid_command(event, status).empty());
}

TEST_CASE_METHOD(HidFixture, "HID sysfs matching distinguishes identical USB DACs and port reuse") {
    auto usb = dir / "0000:00:14.0/usb1/1-2";
    auto input = usb / "1-2:1.3/0003:152A:8750.0001/input/input5";
    auto event = dir / "event5";
    fs::create_directories(input);
    fs::create_directory(event);
    fs::create_directory_symlink(fs::absolute(input), event / "device");
    std::ofstream(usb / "idVendor") << "152a\n";
    std::ofstream(usb / "idProduct") << "8750\n";
    std::ofstream(usb / "serial") << "E30II-001\n";
    auto audio = MockAudioBackend().snapshot();
    auto id = sink_id(audio, audio.sinks.front());
    auto sound = dir / "sound";
    REQUIRE(matches_usb_input(id, event, sound));
    id.identifiers["device.bus_path"] = "pci-0000:00:14.0-usb-0:3:1.0";
    REQUIRE_FALSE(matches_usb_input(id, event, sound));
    id.identifiers.erase("device.bus_path");
    REQUIRE(matches_usb_input(id, event, sound));
    std::ofstream(usb / "serial") << "E30II-002\n";
    REQUIRE_FALSE(matches_usb_input(id, event, sound));
    std::ofstream(usb / "serial") << "E30II-001\n";
    std::ofstream(usb / "idProduct") << "0001\n";
    REQUIRE_FALSE(matches_usb_input(id, event, sound));
}

TEST_CASE_METHOD(HidFixture, "HID opt-in survives edits but not replacement of a USB DAC") {
    AudioApi api(dir / "config.yaml", std::make_unique<MockAudioBackend>(), true, [] {},
                 std::make_shared<LogStore>());
    auto audio = api.snapshot();
    auto id = sink_id(audio, audio.sinks.front());
    auto path = "/api/devices/" + id.key;
    auto status = [&] { return api.request("GET", path + "/hid-status", "").body; };
    REQUIRE(status().at("enabled") == false);
    REQUIRE(api.request("PUT", path + "/hid-buttons", R"({"enabled":1})").status == 400);
    REQUIRE(api.request("PUT", path + "/hid-buttons",
                        R"({"enabled":true,"last_input_path":"/etc/passwd"})").status == 400);
    REQUIRE(api.request("PUT", path + "/hid-buttons", R"({"enabled":true})").status == 200);
    REQUIRE(api.inventory().hid.contains(id.key));
    api.hid_connection(id, "/dev/input/event5");
    REQUIRE(status().at("connected") == true);
    REQUIRE(api.request("PUT", path, R"({"alias":"Desk"})").status == 200);
    api.hid_connection(id, "");
    auto saved = status();
    REQUIRE(saved.at("enabled") == true);
    REQUIRE(saved.at("last_input_path") == "/dev/input/event5");
    REQUIRE(saved.at("connected") == false);
    id.identifiers["device.serial"] = "different";
    REQUIRE_FALSE(DeviceStore(dir).device(id).hid_buttons.enabled);
    REQUIRE(api.request("PUT", path + "/hid-buttons", R"({"enabled":false})").status == 200);
    REQUIRE(api.inventory().hid.empty());
}

TEST_CASE_METHOD(HidFixture, "HID reports a matched input open failure once and recovers on retry") {
    auto logs = std::make_shared<LogStore>();
    AudioApi api(dir / "config.yaml", std::make_unique<MockAudioBackend>(), true, [] {}, logs);
    auto audio = api.snapshot();
    auto id = sink_id(audio, audio.sinks.front());
    auto path = "/api/devices/" + id.key;
    auto status = [&] { return api.request("GET", path + "/hid-status", "").body; };
    REQUIRE(api.request("PUT", path + "/hid-buttons", R"({"enabled":true})").status == 200);
    asio::io_context io;
    int pipes[2];
    REQUIRE(pipe2(pipes, O_NONBLOCK | O_CLOEXEC) == 0);
    int attempts = 0;
    auto listener = std::make_shared<HidButtons>(io, [&]() -> HidButtons::OpenResult {
        if (++attempts <= 2) return {-1, "/dev/input/event5", EACCES};
        return {pipes[0], "/dev/input/event5"};
    }, [] { return fs::path{}; }, [&](const std::string& input, int error) {
        api.hid_connection(id, input, error);
    }, 1ms);
    listener->start();
    while (attempts < 2) REQUIRE(io.run_one() == 1);
    auto failed = status();
    REQUIRE(failed.at("connected") == false);
    REQUIRE(failed.at("last_input_path") == "");
    auto errors = logs->recent({"error", "audio", "/dev/input/event5"});
    REQUIRE(errors.size() == 1);
    REQUIRE(errors.front().message.find("errno " + std::to_string(EACCES)) != std::string::npos);
    REQUIRE(failed.at("error") == errors.front().message);
    while (attempts < 3) REQUIRE(io.run_one() == 1);
    auto recovered = status();
    REQUIRE(recovered.at("connected") == true);
    REQUIRE(recovered.at("last_input_path") == "/dev/input/event5");
    REQUIRE(recovered.at("error") == "");
    listener->stop();
    close(pipes[1]);
    io.run();
}

TEST_CASE_METHOD(HidFixture, "HID reader retries EOF and sends a command from a fragmented frame") {
    using Socket = asio::local::stream_protocol;
    asio::io_context io;
    auto socket = dir / "player.sock";
    Socket::acceptor server(io, Socket::endpoint(socket.string()));
    std::vector<std::string> commands, connections;
    auto serve = [&]() -> asio::awaitable<void> {
        for (int i = 0; i < 2; ++i) {
            auto client = co_await server.async_accept(asio::use_awaitable);
            std::string line;
            co_await asio::async_read_until(client, asio::dynamic_buffer(line), '\n', asio::use_awaitable);
            commands.push_back(line);
            std::string reply = "ok";
            if (line == "status-kv\n") reply += "\nplayer_volume=36\nplayer_muted=0\n";
            co_await asio::async_write(client, asio::buffer(reply), asio::use_awaitable);
        }
    };
    auto served = asio::co_spawn(io, serve(), asio::use_future);
    int pipes[2][2];
    for (auto& pair : pipes) REQUIRE(pipe2(pair, O_NONBLOCK | O_CLOEXEC) == 0);
    int attempts = 0;
    auto listener = std::make_shared<HidButtons>(io, [&]() -> HidButtons::OpenResult {
        if (attempts >= 2) return {};
        int index = attempts++;
        return {pipes[index][0], "event" + std::to_string(index)};
    }, [&] { return socket; }, [&](const std::string& path, int) { connections.push_back(path); }, 5ms);
    listener->start();
    close(pipes[0][1]);
    auto event = key(KEY_VOLUMEUP);
    auto bytes = reinterpret_cast<const char*>(&event);
    REQUIRE(write(pipes[1][1], bytes, 4) == 4);
    io.run_for(40ms);
    REQUIRE(connections == std::vector<std::string>{"event0", "", "event1"});
    REQUIRE(commands.empty());
    REQUIRE(write(pipes[1][1], bytes + 4, sizeof(event) - 4) == sizeof(event) - 4);
    io.run_for(80ms);
    REQUIRE(commands == std::vector<std::string>{"status-kv\n", "player-vol 41\n"});
    REQUIRE(served.wait_for(0ms) == std::future_status::ready);
    served.get();
    listener->stop();
    close(pipes[1][1]);
    io.run();
    REQUIRE_FALSE(listener->connected());
}
