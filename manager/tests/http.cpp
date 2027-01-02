#include "http_server.h"
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <future>
#include <fstream>
#include <thread>
#include <zlib.h>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using asio::ip::tcp;
using nlohmann::json;

template<bool Ingress>
struct HttpFixture {
    asio::io_context io, client;
    std::shared_ptr<manager::LogStore> logs = std::make_shared<manager::LogStore>();
    char data[32] = "/tmp/manager-http-XXXXXX";
    std::shared_ptr<manager::ProcessSupervisor> supervisor =
        std::make_shared<manager::ProcessSupervisor>(io, logs, [](int) {});
    manager::HttpServer server{io, {.port = 0, .data = mkdtemp(data),
                                    .default_pa = std::filesystem::path(data) / "legacy.pa",
                                    .ingress_only = Ingress,
                                    .mock_hardware = true}, logs, supervisor};
    tcp::endpoint endpoint{asio::ip::address_v4::loopback(), server.port()};
    std::jthread worker{[this] { io.run(); }};
    ~HttpFixture() {
        io.stop();
        worker.join();
        std::filesystem::remove_all(data);
    }

    http::response<http::string_body> get(std::string_view path, bool denied = false,
                                          http::verb method = http::verb::get, std::string body = {}) {
        tcp::socket socket(client);
        if (denied) {
            socket.open(tcp::v4());
            socket.bind({asio::ip::make_address("127.0.0.2"), 0});
        }
        socket.connect(endpoint);
        http::request<http::string_body> request(method, path, 11);
        request.body() = std::move(body);
        request.prepare_payload();
        request.set(http::field::host, "localhost");
        request.set("X-Ingress-Path", "/api/hassio_ingress/example");
        request.set("X-Forwarded-For", "172.30.32.2");
        http::write(socket, request);
        beast::flat_buffer buffer;
        http::response<http::string_body> response;
        http::read(socket, buffer, response);
        return response;
    }
};
using Fixture = HttpFixture<true>;
using Standalone = HttpFixture<false>;

TEST_CASE_METHOD(Standalone, "Standalone denies custom sink mutations and legacy scans") {
    REQUIRE(get("/api/sinks").result_int() == 200);
    REQUIRE(get("/api/sinks/import/scan").result_int() == 403);
    for (auto path : {"remap", "combine", "remap-batch", "import", "desk/reload", "desk/test-tone"})
        REQUIRE(get(std::string("/api/sinks/") + path, false, http::verb::post).result_int() == 403);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put).result_int() == 403);
    REQUIRE(get("/api/sinks/desk", false, http::verb::delete_).result_int() == 403);
}

TEST_CASE_METHOD(Fixture, "Ingress scans the configured legacy file, not the container default") {
    REQUIRE(get("/api/sinks/import/scan").result_int() == 404);
    std::ofstream(std::filesystem::path(data) / "legacy.pa")
        << "load-module module-combine-sink sink_name=rooms slaves=left,right\n";
    auto result = get("/api/sinks/import/scan");
    REQUIRE(result.result_int() == 200);
    REQUIRE(json::parse(result.body())["sinks"].front()["name"] == "rooms");
}

TEST_CASE_METHOD(Fixture, "Ingress manages live sinks only in Advanced Mode") {
    auto post = [&](std::string path, std::string body = "") {
        return get("/api/sinks/" + path, false, http::verb::post, body).result_int();
    };
    auto name = json::parse(get("/api/devices").body()).back()["sink"]["name"];
    auto body = json{{"name", "desk"}, {"master_sink", name}, {"master_channel_map", {"rear-left"}}}.dump();
    REQUIRE(post("remap", body) == 409);
    auto dir = std::filesystem::path(data) / "advanced";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "config.yaml") << "{}";
    REQUIRE(post("remap", body) == 200);
    REQUIRE(post("desk/test-tone") == 200);
    REQUIRE(post("desk/reload") == 200);
    REQUIRE(post("absent/reload") == 404);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put, R"({"volume":2.5})").result_int() == 400);
    REQUIRE(get("/api/sinks/desk/volume", false, http::verb::put, R"({"volume":42})").result_int() == 200);
    auto desk = json::parse(get("/api/sinks").body())["sinks"].front();
    REQUIRE(desk["loaded"] == true);
    REQUIRE(desk["live_volume"] == 42);
    REQUIRE(get("/api/sinks/desk", false, http::verb::delete_).result_int() == 200);
    REQUIRE(json::parse(get("/api/sinks").body())["sinks"].empty());
}

TEST_CASE_METHOD(Standalone, "Standalone audio discovery is read-only even with ingress headers") {
    REQUIRE(json::parse(get("/api/status").body())["read_only"] == true);
    for (auto path : {"/api/devices", "/api/cards"}) {
        auto result = json::parse(get(path).body());
        REQUIRE(result.size() == 2);
        auto target = std::string(path) + "/" + result.at(0).at("key").get<std::string>();
        for (auto method : {http::verb::put, http::verb::post, http::verb::delete_})
            REQUIRE(get(target, false, method).result_int() == 403);
        for (auto suffix : {"/profile", "/mute", "/boot-mute", "/max-volume"})
            REQUIRE(get(target + suffix, false, http::verb::put).result_int() == 403);
        REQUIRE(get(target + "/test-tone", false, http::verb::post).result_int() == 403);
    }
    REQUIRE_FALSE(std::filesystem::exists(std::filesystem::path(data) / "advanced"));
}

TEST_CASE_METHOD(Fixture, "Saving card and device limits reports whether they are enforced") {
    bool advanced = false;
    SECTION("Basic saves limits without changing the volume") {}
    SECTION("Advanced enforces limits immediately") {
        auto dir = std::filesystem::path(data) / "advanced";
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "config.yaml") << "{}";
        advanced = true;
    }
    auto devices = [&] { return json::parse(get("/api/devices").body()); };
    auto key = devices().front()["key"].get<std::string>();
    for (const auto& path : {"/api/cards/" + key + "/max-volume", "/api/devices/" + key}) {
        auto response = get(path, false, http::verb::put, R"({"max_volume":30})");
        REQUIRE(response.result_int() == 200);
        REQUIRE(json::parse(response.body()).at("enforced") == advanced);
    }
    REQUIRE(devices().front()["max_volume"] == 30);
    REQUIRE(devices().front()["sink"]["volume"] == (advanced ? 30 : 75));
}

TEST_CASE_METHOD(Fixture, "Ingress device settings, test tones and card controls") {
    auto advanced = std::filesystem::path(data) / "advanced";
    std::filesystem::create_directories(advanced);
    std::ofstream(advanced / "config.yaml") << "{}";
    auto devices = [&] { return json::parse(get("/api/devices").body()); };
    auto cards = [&] { return json::parse(get("/api/cards").body()); };
    auto device = "/api/devices/" + devices()[1]["key"].get<std::string>();
    auto card = "/api/cards/" + cards()[1]["key"].get<std::string>();
    auto put = [&](const std::string& path, const std::string& body) {
        return get(path, false, http::verb::put, body).result_int();
    };
    REQUIRE(devices()[1]["capabilities"]["channels"] == 8);
    REQUIRE(devices()[0]["capabilities"]["rates"].back() == 192000);
    REQUIRE(get(device, true, http::verb::put, R"({"hidden":true})").result_int() == 403);
    REQUIRE(put(device, R"({"max_volume":101})") == 400);
    REQUIRE(put(device, R"({"hidden":"yes"})") == 400);
    REQUIRE(put(device, "{") == 400);
    REQUIRE(put("/api/devices/unknown", "{}") == 404);
    REQUIRE(put(card + "/profile", R"({"profile_name":"missing"})") == 400);
    REQUIRE(put(card + "/boot-mute", R"({"boot_muted":"yes"})") == 400);
    REQUIRE(put(card + "/mute", R"({"muted":1})") == 400);
    auto tone = [&](std::string body) {
        return get(device + "/test-tone", false, http::verb::post, body).result_int();
    };
    REQUIRE(tone("") == 200);
    REQUIRE(tone(R"({"channel":"side-left"})") == 200);
    REQUIRE(tone(R"({"channel":"missing"})") == 400);
    REQUIRE(tone(R"({"frequency_hz":4294968296})") == 400);
    REQUIRE(tone(R"({"amplitude":1.1})") == 400);
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    socket.handshake("localhost", "/ws/status");
    beast::flat_buffer initial, event;
    socket.read(initial);
    REQUIRE(put(device, R"({"alias":"Den","hidden":true,"max_volume":45})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 45);
    socket.read(event);
    REQUIRE(json::parse(beast::buffers_to_string(event.data()))["type"] == "devices_changed");
    socket.close(ws::close_code::normal);
    REQUIRE(put(card + "/boot-mute", R"({"boot_muted":"muted"})") == 200);
    REQUIRE(put(card + "/profile", R"({"profile_name":"output:analog-surround-51"})") == 200);
    REQUIRE(devices()[1]["capabilities"]["channels"] == 6);
    REQUIRE(devices()[1]["sink"]["volume"] == 45);
    REQUIRE(devices()[1]["alias"] == "Den");
    REQUIRE(devices()[1]["hidden"] == true);
    REQUIRE(cards()[1]["boot_muted"] == "muted");
    REQUIRE(put(card + "/mute", R"({"muted":true})") == 200);
    REQUIRE(cards()[1]["muted"] == true);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":-5})") == 400);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":150})") == 400);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":1.5})") == 400);
    REQUIRE(devices()[1]["max_volume"] == 45);
    REQUIRE(put(card + "/max-volume", R"({"max_volume":0})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 0);
    REQUIRE(cards()[1]["max_volume"] == 0);
    REQUIRE(devices()[1]["max_volume"] == 45);
    REQUIRE(put(card + "/profile", R"({"profile_name":"off"})") == 200);
    REQUIRE(cards()[1]["off"] == true);
    REQUIRE(devices().size() == 1);
    REQUIRE(put(card + "/profile", R"({"profile_name":"output:analog-stereo"})") == 200);
    REQUIRE(devices()[1]["sink"]["volume"] == 0);
}

TEST_CASE_METHOD(Fixture, "Player API is read-only even for ingress clients") {
    REQUIRE(json::parse(get("/api/players").body()).empty());
    asio::post(io, [this] {
        manager::ManagedProcessSpec spec;
        spec.id = "basic";
        spec.port = 8930;
        spec.executable = "/bin/sleep";
        spec.args = {"10"};
        supervisor->start(spec);
    });
    auto players = json::parse(get("/api/players").body());
    REQUIRE(players[0]["id"] == "basic");
    REQUIRE(players[0]["port"] == 8930);
    REQUIRE(players[0]["running"] == true);
    REQUIRE(players[0]["pid"] > 0);
    REQUIRE(json::parse(get("/api/status").body())["players_count"] == 1);
    REQUIRE(get("/api/players", false, http::verb::post).result_int() == 405);
    REQUIRE(get("/api/mode/promote").result_int() == 404);
    REQUIRE(get("/api/mode/promote", true, http::verb::post).result_int() == 403);
    REQUIRE(get("/api/mode/promote", false, http::verb::post).result_int() == 405);
    REQUIRE(json::parse(get("/api/status").body())["mode"] == "basic");
    REQUIRE_FALSE(std::filesystem::exists(std::filesystem::path(data) / "advanced/config.yaml"));
}

TEST_CASE("Dual-stack ingress checks the mapped IPv4 address") {
    using asio::ip::make_address;
    REQUIRE(manager::IngressGuard::allows(make_address("::ffff:172.30.32.2")));
    REQUIRE(manager::IngressGuard::allows(make_address("::ffff:127.0.0.1")));
    REQUIRE_FALSE(manager::IngressGuard::allows(make_address("::ffff:192.168.1.10")));
}

TEST_CASE_METHOD(Fixture, "Ingress keeps serving after a client resets before dispatch") {
    io.stop();
    worker.join();
    tcp::socket socket(client);
    socket.connect(endpoint);
    socket.set_option(asio::socket_base::linger(true, 0));
    socket.close();

    io.restart();
    worker = std::jthread([this] { io.run(); });
    REQUIRE(get("/api/health").result_int() == 200);
}

TEST_CASE_METHOD(Fixture, "HTTP health, status, startup and filtered log history") {
    for (auto path : {"/api/health", "/api/health/live", "/api/health/ready"})
        REQUIRE(get(path).result_int() == 200);
    REQUIRE(get("/api/status", true).result_int() == 403);
    auto status = json::parse(get("/api/status").body());
    REQUIRE(status["mode"] == "basic");
    REQUIRE(status["mock_hardware"] == true);
    REQUIRE(status["read_only"] == false);
    REQUIRE(status["rss_bytes"] > 0);
    REQUIRE(json::parse(get("/api/startup").body()).is_array());
    logs->append({{}, "info", "audio", "test", "new sink"});
    logs->append({{}, "warn", "audio", "test", "new sink"});
    auto history = json::parse(get("/api/logs?category=audio&level=info&search=new%20sink&limit=1").body());
    REQUIRE(history.size() == 1);
    REQUIRE(history[0]["level"] == "info");
    REQUIRE(get("/api/logs?limit=-1").result_int() == 400);
    REQUIRE(get("/api/missing").result_int() == 404);
}

TEST_CASE_METHOD(Fixture, "Embedded SPA is valid gzip at root and nested routes") {
    auto page = get("/");
    REQUIRE(page[http::field::content_encoding] == "gzip");
    REQUIRE_FALSE(page[http::field::etag].empty());
    REQUIRE(get("/players/one").body() == page.body());
    unsigned char output[4096]{};
    z_stream stream{};
    stream.next_in = reinterpret_cast<unsigned char*>(page.body().data());
    stream.avail_in = page.body().size();
    stream.next_out = output;
    stream.avail_out = sizeof(output);
    REQUIRE(inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK);
    REQUIRE(inflate(&stream, Z_FINISH) == Z_STREAM_END);
    inflateEnd(&stream);
    std::string html(reinterpret_cast<char*>(output), stream.total_out);
    REQUIRE(html.find("Local Audio") != html.npos);
    REQUIRE(page[http::field::content_type].starts_with("text/html"));
    auto css = html.find(".css\"");
    REQUIRE(css != html.npos);
    auto start = html.rfind("/assets/", css);
    REQUIRE(start != html.npos);
    auto style = get(html.substr(start, css + 4 - start));
    REQUIRE(style[http::field::content_type] == "text/css");
    REQUIRE(style[http::field::content_encoding] == "gzip");
    auto js = html.find(".js\"");
    if (js != html.npos) {
        auto script = html.rfind("/assets/", js);
        REQUIRE(script != html.npos);
        REQUIRE(get(html.substr(script, js + 3 - script))[http::field::content_type] == "application/javascript");
        REQUIRE(get("/favicon.svg")[http::field::content_type] == "image/svg+xml");
    }
    REQUIRE(get("/assets/missing.js").result_int() == 404);
    REQUIRE(get("/assets/missing").result_int() == 404);
    REQUIRE(get("/missing.png").result_int() == 404);
}

static json read_message(ws::stream<tcp::socket>& socket) {
    beast::flat_buffer buffer;
    socket.read(buffer);
    return json::parse(beast::buffers_to_string(buffer.data()));
}

TEST_CASE_METHOD(Fixture, "A non-string WebSocket log filter records a session error") {
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    socket.handshake("localhost", "/ws/logs");
    REQUIRE(read_message(socket).empty());

    auto notification = std::make_shared<std::promise<manager::LogEntry>>();
    auto entry = notification->get_future();
    auto id = logs->subscribe([notification](const manager::LogEntry& log) {
        notification->set_value(log);
    });
    socket.write(asio::buffer(std::string(R"({"level":123})")));
    REQUIRE(entry.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    logs->unsubscribe(id);
    auto error = entry.get();
    REQUIRE(error.level == "error");
    REQUIRE(error.message.find("type_error") != std::string::npos);
}

TEST_CASE_METHOD(Fixture, "WebSockets send status updates and filtered live logs") {
    ws::stream<tcp::socket> socket(client);
    socket.next_layer().connect(endpoint);
    SECTION("status") {
        socket.handshake("localhost", "/ws/status");
        auto status = read_message(socket);
        REQUIRE(status["mode"] == "basic");
        REQUIRE(status["players"].is_array());
        REQUIRE(read_message(socket)["uptime_seconds"] >= 1);
    }
    SECTION("logs") {
        logs->append({{}, "info", "audio", "test", "history"});
        socket.handshake("localhost", "/ws/logs");
        REQUIRE(read_message(socket)[0]["message"] == "history");
        socket.write(asio::buffer(std::string(R"({"type":"subscribe","level":"warn"})")));
        REQUIRE(read_message(socket)["type"] == "subscribed");
        logs->append({{}, "info", "audio", "test", "ignored"});
        logs->append({{}, "warn", "audio", "test", "live"});
        REQUIRE(read_message(socket)["message"] == "live");
    }
    socket.close(ws::close_code::normal);
}
