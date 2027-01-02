#include "triggers/engine.h"
#include "triggers/hardware.h"
#include <catch2/catch_test_macros.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <future>

using namespace manager::triggers;
using nlohmann::json;
using namespace std::chrono_literals;

struct RelayFixture {
    char dir[40] = "/tmp/manager-triggers-XXXXXX";
    std::filesystem::path path = std::filesystem::path(mkdtemp(dir)) / "triggers.yaml";
    boost::asio::thread_pool pool{0};
    std::shared_ptr<manager::LogStore> logs = std::make_shared<manager::LogStore>();
    json live;
    ~RelayFixture() { std::filesystem::remove_all(dir); }
};

TEST_CASE_METHOD(RelayFixture, "FTDI initialization failures are visible in manager logs") {
    Engine engine(pool, path, true, [&](json state) { live = std::move(state); },
        [](const json&, bool) -> std::unique_ptr<IRelayBoard> { throw FtdiError("Cannot initialize FTDI/libusb"); },
        logs);
    engine.request("PUT", "/api/triggers/enabled", {{"enabled", true}}, true);
    auto board = discover(true).front();
    engine.request("POST", "/api/triggers/boards", board, true);
    REQUIRE(live["boards"][0]["connected"] == false);
    REQUIRE(logs->recent().size() == 1);
    REQUIRE(logs->recent().front().message.find("FTDI/libusb") != std::string::npos);
}

TEST_CASE_METHOD(RelayFixture, "Failed OFF retries on the timer without disabling other channels or leaking URLs") {
    struct Flaky : IRelayBoard {
        int failures = 2;
        void set(int channel, bool on, CommandWindow) override {
            if (channel == 1 && !on && failures-- > 0)
                throw std::runtime_error("https://user:secret@host/?token=private");
        }
    };
    boost::asio::thread_pool worker(1);
    std::promise<void> recovered;
    manager::AudioResponse failed{}, other{};
    bool waiting = false;
    Engine engine(worker, path, true, [&](json state) {
        live = std::move(state);
        if (waiting && live["boards"][0]["channels"][0]["power"] == false) recovered.set_value();
    }, [](const json&, bool) { return std::make_unique<Flaky>(); }, logs);
    boost::asio::post(worker, [&] {
        engine.request("PUT", "/api/triggers/enabled", {{"enabled", true}}, true);
        engine.request("POST", "/api/triggers/boards",
                       {{"type", "virtual"}, {"channel_count", 2}, {"startup_behavior", "AllOn"}}, true);
        auto root = "/api/triggers/boards/" + live["boards"][0]["id"].get<std::string>();
        failed = engine.request("POST", root + "/1/test", {{"on", false}}, true);
        other = engine.request("POST", root + "/2/test", {{"on", false}}, true);
        waiting = true;
    });
    auto status = recovered.get_future().wait_for(5s);
    worker.stop();
    worker.join();
    REQUIRE(status == std::future_status::ready);
    REQUIRE(failed.status == 503);
    REQUIRE(failed.body["error"] == "The relay board or webhook did not respond");
    REQUIRE(other.status == 200);
    REQUIRE(other.body["boards"][0]["channels"][0]["scheduled_off_time"].is_number());
    REQUIRE(live["boards"][0]["connected"] == true);
    REQUIRE(live["boards"][0]["channels"][1]["power"] == false);
    auto entries = logs->recent();
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].message.find("retrying in 1s") != std::string::npos);
    CHECK(entries[1].message.find("retrying in 2s") != std::string::npos);
    CHECK(json(entries).dump().find("secret") == std::string::npos);
    CHECK(json(entries).dump().find("private") == std::string::npos);
}

TEST_CASE_METHOD(RelayFixture, "Playback supersedes a pending failed OFF even when cached power is ON") {
    Channel ch;
    ch.power = true;
    ch.retry = false;
    ch.due = Clock::now() + 1s;
    auto now = Clock::now();
    ch.update({{"custom_sink_names", {"desk"}}, {"on_delay_seconds", 0}}, {"desk"}, now);
    REQUIRE_FALSE(ch.retry.has_value());
    REQUIRE(ch.due == now);
    REQUIRE(ch.active);
}

TEST_CASE_METHOD(RelayFixture, "Shutdown reaches hardware first and shares one deadline across slow webhooks") {
    using boost::asio::ip::tcp;
    boost::asio::io_context io;
    tcp::acceptor listener(io, {boost::asio::ip::address_v4::loopback(), 0});
    listener.non_blocking(true);
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port());
    struct Physical : IRelayBoard {
        Clock::time_point& switched;
        explicit Physical(Clock::time_point& switched) : switched(switched) {}
        void set(int, bool, CommandWindow) override { switched = Clock::now(); }
    };
    Clock::time_point switched{};
    Engine engine(pool, path, true, [](json) {},
        [&](const json& config, bool) -> std::unique_ptr<IRelayBoard> {
            if (config.at("type") == "virtual") return open_board(config, false);
            return std::make_unique<Physical>(switched);
        }, logs);
    engine.request("PUT", "/api/triggers/enabled", {{"enabled", true}}, true);
    json config{{"type", "virtual"}, {"channel_count", 1}, {"startup_behavior", "NoChange"},
                {"channels", json::array({{{"webhook_off_url", url}}})}};
    for (int i = 0; i < 2; ++i)
        REQUIRE(engine.request("POST", "/api/triggers/boards", config, true).status == 200);
    json gpio{{"type", "gpio"}, {"id", "GPIO:00000001"}, {"lines", {12}}, {"startup_behavior", "NoChange"}};
    REQUIRE(engine.request("POST", "/api/triggers/boards", gpio, true).status == 200);
    auto start = Clock::now();
    engine.interrupt();
    engine.shutdown();
    CHECK(switched >= start);
    CHECK(switched - start < 200ms);
    CHECK(Clock::now() - start < 900ms);
    for (int i = 0; i < 2; ++i) {
        boost::system::error_code ec;
        auto socket = listener.accept(ec);
        REQUIRE_FALSE(ec);
    }
    REQUIRE(logs->recent().size() == 2);
}

TEST_CASE("Trigger union cancels a delayed start and counts down only after the last stop") {
    Channel ch;
    json config{{"custom_sink_names", {"a", "b"}}, {"on_delay_seconds", 0.3}, {"off_delay_seconds", 60}};
    auto now = Clock::now();
    ch.update(config, {"a"}, now);
    REQUIRE(ch.due == now + 300ms);
    ch.update(config, {}, now + 100ms);
    REQUIRE(ch.due == Clock::time_point::max());
    ch.update(config, {"a", "b"}, now);
    ch.power = true;
    ch.due = Clock::time_point::max();
    ch.update(config, {"b"}, now + 1s);
    REQUIRE_FALSE(ch.scheduled_off);
    ch.update(config, {}, now + 2s);
    REQUIRE(ch.due == now + 62s);
    REQUIRE(ch.scheduled_off);
    ch.update(config, {"a"}, now + 3s);
    REQUIRE_FALSE(ch.scheduled_off);
    REQUIRE(ch.due == Clock::time_point::max());
}

TEST_CASE("Webhooks accept HTTP schemes only") {
    REQUIRE(valid_webhook(""));
    REQUIRE(valid_webhook("http://localhost:8000/test"));
    REQUIRE(valid_webhook("https://user:secret@example.org/token"));
    REQUIRE_FALSE(valid_webhook("file:///tmp/test"));
    REQUIRE_FALSE(valid_webhook("ftp://example.org"));
}

TEST_CASE_METHOD(RelayFixture, "NoChange reconnect uses fresh levels and re-energizes active GPIO") {
    struct Gpio : IRelayBoard {
        int& writes;
        explicit Gpio(int& writes) : writes(writes) {}
        uint16_t initial_levels() override { return 2; }
        void set(int channel, bool on, CommandWindow) override {
            REQUIRE(channel == 1);
            REQUIRE(on);
            ++writes;
        }
    };
    int writes = 0;
    Engine engine(pool, path, true, [&](json state) { live = std::move(state); },
        [&](const json&, bool) { return std::make_unique<Gpio>(writes); });
    engine.request("PUT", "/api/triggers/enabled", {{"enabled", true}}, true);
    json board{{"type", "gpio"}, {"id", "GPIO:00000001"}, {"lines", {12, 23}},
               {"startup_behavior", "NoChange"}, {"channels", json::array({{{"custom_sink_names", {"desk"}}}})}};
    REQUIRE(engine.request("POST", "/api/triggers/boards", board, true).status == 200);
    REQUIRE(live["boards"][0]["channels"][1]["power"] == true);
    engine.playback("a", "desk", true);
    REQUIRE(writes == 1);
    REQUIRE(engine.request("POST", "/api/triggers/boards/GPIO:00000001/reconnect", json::object(), true).status == 200);
    REQUIRE(writes == 2);
}

TEST_CASE_METHOD(RelayFixture, "Only a selected CH340 port is identified as a relay") {
    Engine engine(pool, path, true, [](json) {});
    auto devices = engine.request("GET", "/api/triggers/discover", {}, false).body;
    auto port = devices.back();
    REQUIRE(port["type"] == "ch340");
    REQUIRE(port["channel_count"] == 0);
    REQUIRE(engine.request("POST", "/api/triggers/boards", port, false).status == 403);
    auto result = engine.request("POST", "/api/triggers/boards", port, true);
    REQUIRE(result.status == 200);
    REQUIRE(result.body["boards"][0]["type"] == "lcus");
    REQUIRE(result.body["boards"][0]["channel_count"] == 4);
    REQUIRE(engine.request("POST", "/api/triggers/boards", port, true).status == 409);
}

TEST_CASE("Relay lifecycle, overrides and sink removal survive a configuration reload") {
    struct Recorder : IRelayBoard {
        std::vector<bool>& writes;
        explicit Recorder(std::vector<bool>& writes) : writes(writes) {}
        void set(int, bool value, CommandWindow) override { writes.push_back(value); }
    };
    char dir[] = "/tmp/manager-relays-XXXXXX";
    auto path = std::filesystem::path(mkdtemp(dir)) / "triggers.yaml";
    boost::asio::thread_pool pool(0);
    std::vector<bool> writes;
    json live;
    Engine engine(pool, path, true, [&](json state) { live = std::move(state); },
        [&](const json&, bool) { return std::make_unique<Recorder>(writes); });
    engine.start();
    auto enabled = engine.request("PUT", "/api/triggers/enabled", {{"enabled", true}}, true);
    REQUIRE(enabled.status == 200);
    json channel{{"custom_sink_names", {"a", "b"}}, {"webhook_on_url", "https://host/private"}};
    json config{{"type", "virtual"}, {"channel_count", 1}, {"channels", json::array({channel})},
                {"startup_behavior", "AllOff"}, {"shutdown_behavior", "AllOn"}};
    auto result = engine.request("POST", "/api/triggers/boards", config, true);
    REQUIRE(result.status == 200);
    REQUIRE(writes == std::vector<bool>{false});
    REQUIRE(live.dump().find("private") == std::string::npos);
    auto root = "/api/triggers/boards/" + live["boards"][0]["id"].get<std::string>();
    auto override_path = root + "/1/override";
    auto current = [&] { return live["boards"][0]["channels"][0]; };
    engine.playback("left", "a", true);
    engine.playback("right", "b", true);
    engine.playback("left", "a", false);
    REQUIRE(current()["power"] == true);
    REQUIRE(current()["scheduled_off_time"].is_null());
    REQUIRE(engine.request("PUT", override_path, {{"enabled", true}}, true).status == 200);
    engine.playback("right", "b", false);
    REQUIRE(current()["scheduled_off_time"].is_null());
    REQUIRE(engine.request("POST", root + "/1/test", {{"on", false}}, true).status == 409);
    REQUIRE(engine.request("PUT", override_path, {{"enabled", false}}, true).status == 200);
    REQUIRE(current()["scheduled_off_time"].is_number());
    engine.remove_sink("a");
    engine.request("POST", root + "/1/test", {{"on", false}}, true);
    REQUIRE_FALSE(writes.back());
    engine.shutdown();
    REQUIRE(writes.back());
    engine.start();
    REQUIRE_FALSE(writes.back());
    REQUIRE(current()["custom_sink_names"] == json::array({"b"}));
    REQUIRE(engine.request("GET", "/api/triggers", {}, false).body.dump().find("private") == std::string::npos);
    REQUIRE(engine.request("PUT", root, {{"shutdown_behavior", "NoChange"}}, true).status == 200);
    auto before = writes.size();
    engine.shutdown();
    REQUIRE(writes.size() == before);
    std::filesystem::remove_all(dir);
}
