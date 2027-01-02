#include "process_supervisor.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <boost/io/ios_state.hpp>
#include <catch2/catch_test_macros.hpp>
#include <iostream>
#include <sstream>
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

TEST_CASE("Watch retries back off to one minute and stop after rejection") {
    WatchBackoff watch;
    auto now = WatchBackoff::Clock::time_point{};
    REQUIRE(watch.ready(now));
    for (auto wait : {1s, 2s, 4s, 8s, 16s, 32s, 60s, 60s}) {
        watch.failed(now, false);
        now += wait;
        REQUIRE_FALSE(watch.ready(now - 1ms));
        REQUIRE(watch.ready(now));
    }
    watch.failed(now, true);
    REQUIRE_FALSE(watch.ready(now + 24h));
}

TEST_CASE("Supervisor watches changes and falls back to status-kv without overlapping requests") {
    asio::io_context io;
    auto path = "/tmp/manager-watch-" + std::to_string(getpid()) + ".sock";
    Local::acceptor listener(io, Local::endpoint(path));
    bool done = false;
    ProcessSupervisor supervisor(io, std::make_shared<LogStore>(), [&](int) { done = true; io.stop(); });
    ManagedProcessSpec spec;
    spec.id = "basic";
    spec.executable = "/bin/sleep";
    spec.args = {"10"};
    spec.control_socket = path;
    std::vector<std::string> states;
    spec.on_status = [&](const PlayerStatusKv& status) { states.push_back(status.state); };
    supervisor.start(spec);
    auto accept = [&](std::string command, std::chrono::milliseconds timeout = 500ms) {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        Local::socket socket(io);
        auto connected = listener.async_accept(socket, asio::use_future);
        while (connected.wait_for(0ms) != std::future_status::ready)
            REQUIRE(io.run_one_until(deadline) == 1);
        connected.get();
        std::string request;
        auto read = asio::async_read_until(socket, asio::dynamic_buffer(request), '\n', asio::use_future);
        while (read.wait_for(0ms) != std::future_status::ready)
            REQUIRE(io.run_one_until(deadline) == 1);
        read.get();
        REQUIRE(request == command + "\n");
        socket.non_blocking(true);
        return socket;
    };
    auto peer = accept("watch");
    auto poll = [&](std::chrono::milliseconds timeout = 500ms) {
        auto socket = accept("status-kv", timeout);
        asio::write(socket, asio::buffer(std::string("ok\nconnected=1\nstate=playing\n")));
        socket.close();
        auto previous = states.size();
        io.run_for(20ms);
        REQUIRE(states.size() == previous + 1);
        REQUIRE(states.back() == "playing");
        REQUIRE(supervisor.playing("basic"));
    };
    SECTION("fragmented and batched snapshots update callbacks and UI without polling") {
        asio::write(peer, asio::buffer(std::string("ok\nconnected=1\nstate=paused\n")));
        io.run_for(20ms);
        REQUIRE(states.empty());
        asio::write(peer, asio::buffer(std::string("\nconnected=1\nstate=playing\npairing_code=123456\n\n")));
        io.run_for(50ms);
        REQUIRE(states == std::vector<std::string>{"paused", "playing"});
        REQUIRE(supervisor.playing("basic"));
        REQUIRE(supervisor.players().dump().find("123456") == std::string::npos);
        supervisor.status_client(true);
        io.run_for(1100ms);
        boost::system::error_code ec;
        listener.non_blocking(true);
        listener.accept(ec);
        REQUIRE(ec == asio::error::would_block);
        auto stopped = asio::co_spawn(io, supervisor.stop("basic"), asio::use_future);
        io.run_for(200ms);
        REQUIRE(stopped.wait_for(0ms) == std::future_status::ready);
        stopped.get();
        char byte;
        peer.read_some(asio::buffer(&byte, 1), ec);
        REQUIRE(ec == asio::error::eof);
    }
    SECTION("shutdown cancels even a stalled handshake") {
        supervisor.stop_all();
        io.run_for(200ms);
        boost::system::error_code ec;
        char byte;
        peer.read_some(asio::buffer(&byte, 1), ec);
        REQUIRE(ec == asio::error::eof);
        REQUIRE(states.empty());
    }
    SECTION("a stalled initial snapshot times out and falls back to polling") {
        asio::write(peer, asio::buffer(std::string("ok\nstate=paused\n")));
        poll(2500ms);
        REQUIRE(states.size() == 1);
    }
    SECTION("explicit rejection keeps polling past the first retry deadline") {
        asio::write(peer, asio::buffer(std::string("error usage: unknown command\n")));
        peer.close();
        poll();
        poll(1500ms);
    }
    SECTION("legacy empty reply") {
        asio::write(peer, asio::buffer(std::string("ok\n")));
        peer.close();
        poll();
    }
    SECTION("a second transient failure delays watch beyond the first retry interval") {
        asio::write(peer, asio::buffer(std::string("ok\nstate=paused\n\n")));
        peer.close();
        poll();
        auto retry = accept("watch", 1500ms);
        retry.close();
        poll();
        poll(1500ms);
    }
    unlink(path.c_str());
    supervisor.stop_all();
    io.run_for(100ms);
    REQUIRE(done);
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
    auto capture_stderr = [&] {
        std::ostringstream container;
        boost::io::ios_rdbuf_saver restore(std::cerr, container.rdbuf());
        supervisor.start(spec);
        io.run_for(2s);
        return container.str();
    };
    SECTION("manual pairing is visible only in player container logs") {
        SECTION("player") {}
        SECTION("line-in") { spec.redact_pairing_stderr = true; }
        std::vector<std::string> live;
        logs->subscribe([&](const LogEntry& entry) { live.push_back(entry.message); });
        spec.args = {"-c", "echo 'Provisioned Pairing PSK: abc'; "
                           "echo 'No server is paired yet. Pairing token, keep private: abc' >&2; "
                           "echo 'Pairing code: 012345' >&2; "
                           "echo 'PIN: 654321'; echo 'password=abc'; echo 'secret=abc'; "
                           "echo 'access_token=abc'"};
        auto container = capture_stderr();
        REQUIRE(result == 0);
        REQUIRE(live.size() == 7);
        REQUIRE(logs->recent().size() == live.size());
        for (auto& line : live) REQUIRE(line == "[pairing credentials omitted]");
        for (auto& entry : logs->recent()) REQUIRE(entry.message == "[pairing credentials omitted]");
        std::istringstream lines(container);
        std::vector<std::string> visible;
        for (std::string line; std::getline(lines, line);)
            if (line != "[pairing credentials omitted]") visible.push_back(line);
        if (spec.redact_pairing_stderr) REQUIRE(visible.empty());
        else REQUIRE(visible == std::vector<std::string>{
            "No server is paired yet. Pairing token, keep private: abc", "Pairing code: 012345"});
    }
    SECTION("only URL authority userinfo is sensitive, including in a second URL") {
        spec.args = {"-c", "echo 'http://172.30.32.1:8929/'; "
                           "echo 'Avahi <http://0pointer.de/blog/>'; "
                           "echo 'http://host/@path http://host?to=@query http://host#@fragment'; "
                           "echo 'ws://user:pass@host/path'; "
                           "echo 'http://host/ then https://user@host'; "
                           "echo 'Serving the pairing token on http://127.0.0.1:8931/ until a server pairs'"};
        auto container = capture_stderr();
        REQUIRE(result == 0);
        const std::string expected =
            "http://172.30.32.1:8929/\nAvahi <http://0pointer.de/blog/>\n"
            "http://host/@path http://host?to=@query http://host#@fragment\n"
            "[pairing credentials omitted]\n[pairing credentials omitted]\n";
        REQUIRE(container == expected +
                "Serving the pairing token on http://127.0.0.1:8931/ until a server pairs\n");
        std::string stored;
        for (auto& entry : logs->recent()) stored += entry.message + "\n";
        REQUIRE(stored == expected + "[pairing credentials omitted]\n");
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
