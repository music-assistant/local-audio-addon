#include "http_server.h"
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <future>
#include <thread>
#include <zlib.h>
#include <yaml-cpp/yaml.h>

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using asio::ip::tcp;
using nlohmann::json;

struct Fixture {
    asio::io_context io, client;
    std::shared_ptr<manager::LogStore> logs = std::make_shared<manager::LogStore>();
    char data[32] = "/tmp/manager-http-XXXXXX";
    std::shared_ptr<manager::ProcessSupervisor> supervisor =
        std::make_shared<manager::ProcessSupervisor>(io, logs, [](int) {});
    manager::HttpServer server{io, {.port = 0, .data = mkdtemp(data), .ingress_only = true,
                                    .mock_hardware = true}, logs, supervisor};
    tcp::endpoint endpoint{asio::ip::address_v4::loopback(), server.port()};
    std::jthread worker{[this] { io.run(); }};
    ~Fixture() {
        io.stop();
        worker.join();
        std::filesystem::remove_all(data);
    }

    http::response<http::string_body> get(std::string_view path, bool denied = false,
                                          http::verb method = http::verb::get) {
        tcp::socket socket(client);
        if (denied) {
            socket.open(tcp::v4());
            socket.bind({asio::ip::make_address("127.0.0.2"), 0});
        }
        socket.connect(endpoint);
        http::request<http::empty_body> request(method, path, 11);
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

TEST_CASE_METHOD(Fixture, "Players and promotion obey ingress and method checks") {
    REQUIRE(json::parse(get("/api/players").body()).empty());
    asio::post(io, [this] {
        manager::ManagedProcessSpec spec;
        spec.id = "basic";
        spec.executable = "/bin/sleep";
        spec.args = {"10"};
        supervisor->start(spec);
    });
    auto players = json::parse(get("/api/players").body());
    REQUIRE(players[0]["id"] == "basic");
    REQUIRE(players[0]["running"] == true);
    REQUIRE(players[0]["pid"] > 0);
    REQUIRE(json::parse(get("/api/status").body())["players_count"] == 1);
    REQUIRE(get("/api/players", false, http::verb::post).result_int() == 405);
    REQUIRE(get("/api/mode/promote").result_int() == 405);
    REQUIRE(get("/api/mode/promote", true, http::verb::post).result_int() == 403);
    REQUIRE(json::parse(get("/api/status").body())["mode"] == "basic");
    auto promoted = get("/api/mode/promote", false, http::verb::post);
    REQUIRE(json::parse(promoted.body())["mode"] == "advanced");
    REQUIRE(YAML::LoadFile(std::string(data) + "/advanced/config.yaml")["advanced_mode"].as<bool>());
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
    REQUIRE(html.find("Scaffold Ready") != html.npos);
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
