#include "mqtt_bridge.h"
#include "settings.h"
#include <catch2/catch_test_macros.hpp>
#include <fstream>

using nlohmann::json;
using namespace manager;

TEST_CASE("Retained messages are deduplicated, retried on failure and cleared on removal") {
    RetainedPublishCache cache;
    Publications sent;
    auto publish = [&](auto& topic, auto& value) {
        sent.emplace(topic, value);
        return value != "failed";
    };
    cache.update({{"state", "on"}, {"config", "old"}}, publish);
    REQUIRE(sent.size() == 2);
    sent.clear();
    cache.update({{"state", "on"}, {"config", "old"}}, publish);
    REQUIRE(sent.empty());
    cache.update({{"state", "failed"}}, publish);
    REQUIRE(sent.at("config").empty());
    sent.clear();
    cache.update({{"state", "failed"}}, publish);
    REQUIRE(sent == Publications{{"state", "failed"}});
}

TEST_CASE("HA device discovery maps commands only to known players and trigger channels") {
    auto status = json::parse(R"({
        "ready":true,"mock_hardware":false,"ingress_only":true,"mode":"advanced",
        "triggers":{"boards":[{"id":"HID:ABCDEF01","connected":true,"channels":[
            {"power":true,"override":false,"scheduled_off_time":123}]}]}})");
    auto players = json::parse(R"([{"id":"desk","name":"Desk","state":"playing",
        "server_name":"MA","raw":{"clock_synced":"1","reconnect_attempts":"2","pin":"private"},
        "output_delay_ms":55}])");
    auto ha = discover("ha", "test", status, players);
    auto components = [&](std::string id) {
        auto payload = json::parse(ha.retained.at("ha/device/" + id + "/config"));
        REQUIRE(payload["device"]["identifiers"][0] == id);
        REQUIRE(payload["availability_topic"] == "test/bridge/availability");
        return payload.at("components");
    };
    auto bridge = components("mra_bridge_addon");
    REQUIRE(bridge.size() == 5);
    REQUIRE(bridge.at("mra_bridge_addon_ready")["platform"] == "binary_sensor");
    auto player = components("mra_player_desk");
    REQUIRE(player.size() == 7);
    auto offset = player.at("mra_player_desk_offset");
    REQUIRE(offset["platform"] == "number");
    REQUIRE(offset["max"] == 5000);
    auto state = json::parse(ha.retained.at("test/mra_player_desk/state"));
    REQUIRE(state["offset"] == 55);
    REQUIRE(state["clock_synced"] == "ON");
    REQUIRE(state.dump().find("private") == std::string::npos);
    auto topic = offset.at("command_topic").get<std::string>();
    auto delay = ha.command(topic, "5000").value();
    REQUIRE(delay.method == "PUT");
    REQUIRE(delay.path == "/api/players/desk/offset");
    REQUIRE(delay.body["offset"] == 5000);
    REQUIRE(ha.command(topic, "15.0").value().body["offset"] == 15);
    for (auto value : {"-1", "5001", "1x", "", "999999999999999"})
        REQUIRE_FALSE(ha.command(topic, value));
    auto restart = ha.command(player.at("mra_player_desk_restart").at("command_topic"), "PRESS").value();
    REQUIRE(restart.method == "POST");
    REQUIRE(restart.path == "/api/players/desk/restart");
    REQUIRE_FALSE(ha.command("test/mra_player_missing/restart/set", "PRESS"));
    auto amp = components("mra_amp_HID_ABCDEF01_1");
    REQUIRE(amp.size() == 4);
    auto sw = amp.at("mra_amp_HID_ABCDEF01_1_override");
    REQUIRE(sw["platform"] == "switch");
    auto on = ha.command(sw.at("command_topic"), "ON").value();
    REQUIRE(on.path == "/api/triggers/boards/HID:ABCDEF01/1/override");
    REQUIRE(on.body["enabled"] == true);
    REQUIRE(ha.command(sw.at("command_topic"), "OFF").value().body["enabled"] == false);
    REQUIRE_FALSE(ha.command(sw.at("command_topic"), "toggle"));

    SECTION("Basic Mode keeps telemetry but cannot command players") {
        status["mode"] = "basic";
    }
    SECTION("standalone cannot command players or amplifiers") {
        status["ingress_only"] = false;
    }
    ha = discover("ha", "test", status, players);
    REQUIRE(ha.routes.empty());
    auto sensors = components("mra_player_desk");
    REQUIRE(sensors.contains("mra_player_desk_state"));
    REQUIRE_FALSE(sensors.contains("mra_player_desk_offset"));
    REQUIRE_FALSE(sensors.contains("mra_player_desk_restart"));
    auto zone = components("mra_amp_HID_ABCDEF01_1");
    REQUIRE(zone.contains("mra_amp_HID_ABCDEF01_1_power"));
    REQUIRE_FALSE(zone.contains("mra_amp_HID_ABCDEF01_1_override"));
}

TEST_CASE("MQTT environment overrides YAML without exposing credentials in status") {
    char dir[] = "/tmp/mqtt-XXXXXX";
    std::filesystem::path root = mkdtemp(dir);
    auto file = root / "mqtt.yaml";
    std::ofstream(file) << "host: saved\nport: 1884\nusername: user\npassword: saved-password\n";
    struct Environment {
        std::map<std::string, std::optional<std::string>> previous;
        void set(const char* key, const char* value) {
            previous.emplace(key, std::getenv(key) ? std::optional<std::string>(std::getenv(key)) : std::nullopt);
            setenv(key, value, 1);
        }
        ~Environment() {
            for (auto& [key, value] : previous)
                if (value) setenv(key.c_str(), value->c_str(), 1);
                else unsetenv(key.c_str());
        }
    } env;
    env.set("MQTT_ENABLED", "true");
    env.set("MQTT_HOST", "localhost");
    env.set("MQTT_PASSWORD", "env-password");
    env.set("MQTT_USE_TLS", "1");
    auto config = mqtt_config(file);
    REQUIRE(config["port"] == 1884);
    REQUIRE(config["username"] == "user");
    REQUIRE(config["password"] == "env-password");
    REQUIRE(config["use_tls"] == true);
    env.set("MQTT_PORT", "8883");
    boost::asio::io_context io;
    MqttBridge bridge(io, {}, {});
    bridge.reload(file);
    REQUIRE(bridge.status()["broker"] == "localhost:8883");
    REQUIRE(bridge.status().dump().find("env-password") == std::string::npos);
    env.set("MQTT_HOST", "user:env-password@localhost");
    bridge.reload(file);
    REQUIRE(bridge.status()["status"] == "error");
    REQUIRE(bridge.status().dump().find("env-password") == std::string::npos);
    std::filesystem::remove_all(root);
}
