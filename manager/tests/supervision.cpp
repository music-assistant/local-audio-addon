#include "process_supervisor.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sys/wait.h>

namespace asio = boost::asio;
using namespace manager;
using namespace std::chrono_literals;
using Local = asio::local::stream_protocol;

TEST_CASE("Crash backoff is per instance, bounded and reset after a stable minute") {
    CrashBackoff first, second;
    for (auto expected : {5s, 10s, 20s, 40s, 60s, 60s})
        REQUIRE(first.next(1s) == expected);
    REQUIRE(second.next(1s) == 5s);
    REQUIRE(first.next(59s) == 60s);
    REQUIRE(first.next(60s) == 5s);
}

TEST_CASE("Control socket reads a complete reply and bounds stalled requests") {
    asio::io_context io;
    auto path = "/tmp/manager-test-" + std::to_string(getpid()) + ".sock";
    Local::acceptor listener(io, Local::endpoint(path));
    Local::socket peer(io);
    std::string received, reply;
    listener.async_accept(peer, [&](auto ec) {
        REQUIRE_FALSE(ec);
        unlink(path.c_str());
        asio::async_read_until(peer, asio::dynamic_buffer(received), '\n', [&](auto ec, size_t) {
            REQUIRE_FALSE(ec);
            if (reply.empty()) return;
            asio::write(peer, asio::buffer(reply));
            peer.close();
        });
    });
    SECTION("preserves unknown fields and separates missing values from zero") {
        reply = "ok\nname=Desk\nconnected=1\nplayer_volume=0\nsample_rate=\n"
                "output_delay_ms=-20\nfuture=a=b\npairing_code=012345\n"
                "server_pairing_token_value=secret\npairing_psk_backup=secret\n";
        auto result = asio::co_spawn(io, ControlSocket::query_status_kv(path), asio::use_future);
        io.run();
        REQUIRE(received == "status-kv\n");
        auto status = result.get();
        REQUIRE(status.name == "Desk");
        REQUIRE(status.connected);
        REQUIRE(status.player_volume == 0);
        REQUIRE_FALSE(status.sample_rate);
        REQUIRE(status.output_delay_ms == -20);
        REQUIRE(status.raw.at("future") == "a=b");
        auto serialized = status.json();
        REQUIRE(status.pending_pin == "012345");
        REQUIRE(serialized.dump().find("012345") == std::string::npos);
        REQUIRE_FALSE(serialized.contains("pairing_code"));
        for (auto key : {"pairing_code", "server_pairing_token_value", "pairing_psk_backup"}) {
            REQUIRE_FALSE(status.raw.contains(key));
            REQUIRE_FALSE(serialized.at("raw").contains(key));
        }
    }
    SECTION("command payload") {
        reply = "ok\npayload\n";
        auto result = asio::co_spawn(io, ControlSocket::send_command(path, "play"), asio::use_future);
        io.run();
        REQUIRE(received == "play\n");
        REQUIRE(result.get() == "payload\n");
    }
    SECTION("timeout or rejection") {
        SECTION("timeout") {}
        SECTION("rejected") { reply = "error not paired\n"; }
        auto result = asio::co_spawn(io, ControlSocket::send_command(path, "pause", 100ms),
                                     asio::use_future);
        io.run();
        try {
            result.get();
            FAIL("expected command failure");
        } catch (const ControlError& error) {
            REQUIRE(error.kind == (reply.empty() ? ControlError::timeout : ControlError::rejected));
        }
    }
}

TEST_CASE("Supervisor drains both pipes, reaps children and propagates failures") {
    asio::io_context io;
    auto logs = std::make_shared<LogStore>();
    int result = -1;
    ProcessSupervisor supervisor(io, logs, [&](int code) { result = code; io.stop(); });
    ManagedProcessSpec spec;
    spec.id = "basic";
    spec.name = "Desk";
    spec.executable = "/bin/sh";
    spec.env_overrides["PLAYER"] = "Desk";
    spec.args = {"-c", "echo \"$PLAYER\"; printf 'last error' >&2; exit 42"};
    SECTION("pairing credentials never reach stored or live web logs") {
        std::vector<std::string> live;
        logs->subscribe([&](const LogEntry& entry) { live.push_back(entry.message); });
        spec.args = {"-c", "echo 'Provisioned Pairing PSK: secret'; "
                           "echo 'Pairing token, keep private: secret' >&2; "
                           "echo 'Pairing code: 012345' >&2"};
        supervisor.start(spec);
        io.run_for(2s);
        REQUIRE(result == 0);
        REQUIRE(live.size() == 3);
        REQUIRE(logs->recent().size() == 3);
        for (auto& line : live) REQUIRE(line == "[pairing credentials omitted]");
        for (auto& entry : logs->recent()) REQUIRE(entry.message == "[pairing credentials omitted]");
    }
    SECTION("fatal exit") {
        supervisor.start(spec);
        io.run_for(2s);
        REQUIRE(result == 42);
        REQUIRE(logs->recent({"", "player", "Desk"}).size() == 1);
        REQUIRE(logs->recent({"", "player", "last error"}).size() == 1);
    }
    SECTION("a signal restarts the basic player after a short delay") {
        spec.executable = "/bin/sleep";
        spec.args = {"10"};
        supervisor.start(spec);
        auto pid = supervisor.players().at(0).at("pid").get<pid_t>();
        REQUIRE(pid > 0);
        REQUIRE(kill(pid, SIGKILL) == 0);
        io.run_for(300ms);
        REQUIRE_FALSE(supervisor.players().at(0).at("running").get<bool>());
        io.run_for(1s);
        auto restarted = supervisor.players().at(0);
        REQUIRE(restarted.at("running") == true);
        REQUIRE(restarted.at("pid") != pid);
        REQUIRE(result == -1);
        supervisor.stop_all();
        io.run_for(2s);
        REQUIRE(result == 0);
    }
    SECTION("an explicit exit with a signal-like code is still fatal") {
        spec.args = {"-c", "exit 137"};
        supervisor.start(spec);
        io.run_for(2s);
        REQUIRE(result == 137);
    }
    SECTION("restart waits five seconds and stop cancels the next retry") {
        spec.restart_policy = RestartPolicy::ExponentialBackoff;
        supervisor.start(spec);
        io.run_for(1s);
        REQUIRE(logs->recent().size() == 2);
        io.run_for(5s);
        REQUIRE(logs->recent().size() == 4);
        supervisor.stop_all();
        REQUIRE(result == 0);
    }
    SECTION("shutdown") {
        int signal = SIGTERM;
        SECTION("cooperative") { spec.args = {"-c", "exec sleep 10"}; }
        SECTION("unresponsive") {
            spec.args = {"-c", "trap '' TERM; exec sleep 10"};
            signal = SIGKILL;
        }
        supervisor.start(spec);
        io.run_for(100ms);
        REQUIRE(supervisor.players().at(0).at("running") == true);
        supervisor.stop_all();
        io.run_for(1900ms);
        REQUIRE(result == 0);
        REQUIRE(supervisor.players().at(0).at("exit_code") == 128 + signal);
    }
    REQUIRE(waitpid(-1, nullptr, WNOHANG) == -1);
    REQUIRE(errno == ECHILD);
}
