#include "process_supervisor.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/redirect_error.hpp>
#include <fcntl.h>
#include <grp.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <iostream>

namespace manager {
namespace asio = boost::asio;
using namespace std::chrono_literals;
using Pipe = asio::posix::stream_descriptor;
using nlohmann::json;

struct ProcessSupervisor::Child {
    ManagedProcessSpec spec;
    Pipe out, err;
    asio::steady_timer restart, poll, drain;
    std::chrono::seconds backoff = 5s;
    pid_t pid{};
    std::optional<int> exit_code;
    bool signaled{};
    PlayerStatusKv status;
    unsigned pipes{};
    bool querying{};

    Child(asio::io_context& io, ManagedProcessSpec spec)
        : spec(std::move(spec)), out(io), err(io), restart(io), poll(io), drain(io) {}
};

static int open_pipe(Pipe& reader) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC)) throw std::system_error(errno, std::generic_category(), "pipe");
    reader.assign(fds[0]);
    return fds[1];
}

[[noreturn]] static void launch(const ManagedProcessSpec& spec, int out, int err) {
    if (dup2(out, STDOUT_FILENO) < 0 || dup2(err, STDERR_FILENO) < 0) _exit(126);
    close_range(3, ~0U, CLOSE_RANGE_CLOEXEC);
    for (auto& [key, value] : spec.env_overrides)
        if (setenv(key.c_str(), value.c_str(), 1)) _exit(126);
    if (spec.uid) {
        const auto& groups = spec.supplementary_groups;
        if (setgroups(groups.size(), groups.data()) || setgid(*spec.gid) || setuid(*spec.uid) ||
            prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
            (!spec.home.empty() && setenv("HOME", spec.home.c_str(), 1))) {
            perror("local-audio-manager: drop privileges");
            _exit(126);
        }
    }
    std::vector<char*> argv{const_cast<char*>(spec.executable.c_str())};
    for (auto& arg : spec.args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    execv(spec.executable.c_str(), argv.data());
    perror("local-audio-manager: execv");
    _exit(127);
}

static asio::awaitable<void> capture(Pipe& pipe, LogStore& logs, std::string name) {
    std::string buffer;
    boost::system::error_code ec;
    do {
        auto n = co_await asio::async_read_until(pipe, asio::dynamic_buffer(buffer, 65536),
            '\n', asio::redirect_error(asio::use_awaitable, ec));
        if (ec == asio::error::not_found) ec.clear();
        if (buffer.empty()) break;
        auto line = buffer.substr(0, n ? n - 1 : buffer.size());
        buffer.erase(0, n ? n : buffer.size());
        std::cerr << line << '\n';
        // The standalone log API should not publish the player's pairing credentials.
        if (line.find("Pairing PSK:") != line.npos || line.find("Pairing token,") != line.npos ||
            line.find("Pairing code:") != line.npos)
            line = "[pairing credentials omitted]";
        logs.append({{}, "info", "player", name, std::move(line)});
    } while (!ec);
}

ProcessSupervisor::ProcessSupervisor(asio::io_context& io, std::shared_ptr<LogStore> logs,
                                     std::function<void(int)> done)
    : io_(io), logs_(std::move(logs)), done_(std::move(done)), signals_(io, SIGCHLD),
      deadline_(io) {
    reap();
}

ProcessSupervisor::~ProcessSupervisor() {
    for (auto& [id, child] : children_) {
        if (!child->pid) continue;
        kill(child->pid, SIGKILL);
        while (waitpid(child->pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
}

void ProcessSupervisor::start(ManagedProcessSpec spec) {
    if (stopping_ || spec.id.empty() || children_.contains(spec.id) ||
        spec.uid.has_value() != spec.gid.has_value())
        throw std::invalid_argument("Invalid player spec or duplicate id");
    auto id = spec.id;
    auto& child = children_[id];
    child = std::make_unique<Child>(io_, std::move(spec));
    spawn(*child);
}

void ProcessSupervisor::spawn(Child& child) {
    Pipe out(io_, open_pipe(child.out));
    Pipe err(io_, open_pipe(child.err));
    auto pid = fork();
    if (pid < 0) throw std::system_error(errno, std::generic_category(), "fork");
    if (!pid) launch(child.spec, out.native_handle(), err.native_handle());
    child.pid = pid;
    child.querying = false;
    child.pipes = 2;
    child.status = {};
    for (auto pipe : {&child.out, &child.err}) {
        asio::co_spawn(io_, capture(*pipe, *logs_, child.spec.name),
            [this, &child, pipe](std::exception_ptr error) {
                if (error) std::rethrow_exception(error);
                pipe->close();
                if (!--child.pipes && !child.pid) finished(child);
            });
    }
    poll(child, 100ms);
}

void ProcessSupervisor::reap() {
    signals_.async_wait([this](boost::system::error_code ec, int) {
        if (ec) return;
        reap();
        for (;;) {
            int status;
            auto pid = waitpid(-1, &status, WNOHANG);
            if (pid < 0 && errno == EINTR) continue;
            if (pid <= 0) break;
            for (auto& [id, ptr] : children_) {
                auto& child = *ptr;
                if (child.pid != pid) continue;
                child.pid = 0;
                child.signaled = WIFSIGNALED(status);
                child.exit_code = child.signaled ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
                child.poll.cancel();
                child.status.connected = false;
                if (!child.pipes) finished(child);
                else {
                    // Hooks may have inherited the write ends. Don't wait forever for EOF.
                    child.drain.expires_after(100ms);
                    child.drain.async_wait([&child](boost::system::error_code ec) {
                        if (!ec) {
                            child.out.close();
                            child.err.close();
                        }
                    });
                }
                break;
            }
        }
    });
}

void ProcessSupervisor::finished(Child& child) {
    child.drain.cancel();
    if (stopping_) return check_stopped();
    if (child.spec.restart_policy == RestartPolicy::ExitOnFailure) {
        if (!child.signaled) {
            result_ = *child.exit_code;
            return stop_all();
        }
        // Match s6: a signal restarts the player, a configuration error does not.
        child.restart.expires_after(1s);
    } else {
        child.restart.expires_after(child.backoff);
        child.backoff = std::min(60s, child.backoff * 2);
    }
    child.restart.async_wait([this, &child](boost::system::error_code ec) {
        if (!ec && !stopping_) spawn(child);
    });
}

void ProcessSupervisor::stop_all() {
    if (stopping_) return;
    stopping_ = true;
    for (auto& [id, child] : children_) {
        child->restart.cancel();
        child->poll.cancel();
        if (child->pid) kill(child->pid, SIGTERM);
    }
    deadline_.expires_after(1500ms);
    deadline_.async_wait([this](boost::system::error_code ec) {
        if (!ec)
            for (auto& [id, child] : children_)
                if (child->pid) kill(child->pid, SIGKILL);
    });
    check_stopped();
}

void ProcessSupervisor::check_stopped() {
    for (auto& [id, child] : children_)
        if (child->pid || child->pipes) return;
    deadline_.cancel();
    done_(result_);
}

void ProcessSupervisor::status_client(bool joined) {
    if (joined) ++viewers_;
    else --viewers_;
    if (joined && viewers_ == 1)
        for (auto& [id, child] : children_) poll(*child, 0ms);
}

void ProcessSupervisor::poll(Child& child, std::chrono::milliseconds delay) {
    if (stopping_ || !child.pid || child.querying || child.spec.control_socket.empty()) return;
    child.poll.expires_after(delay);
    child.poll.async_wait([this, &child](boost::system::error_code ec) {
        if (ec || stopping_ || !child.pid || child.querying) return;
        child.querying = true;
        asio::co_spawn(io_, ControlSocket::query_status_kv(child.spec.control_socket),
            [this, &child, pid = child.pid](std::exception_ptr error, PlayerStatusKv status) {
                if (child.pid != pid || stopping_) return;
                child.querying = false;
                if (!error) child.status = std::move(status);
                else child.status.connected = false;
                poll(child, viewers_ ? 1s : 5s);
            });
    });
}

json ProcessSupervisor::players() const {
    auto players = json::array();
    for (auto& [id, child] : children_) {
        auto item = child->status.json();
        item["id"] = id;
        if (child->spec.port) item["port"] = *child->spec.port;
        if (child->status.name.empty()) item["name"] = child->spec.name;
        item["running"] = child->pid != 0;
        item["pid"] = child->pid;
        item["exit_code"] = child->exit_code ? json(*child->exit_code) : json(nullptr);
        players.push_back(std::move(item));
    }
    return players;
}

json ProcessSupervisor::basic_summary() const {
    auto it = children_.find("basic");
    if (it == children_.end()) return nullptr;
    return {{"running", it->second->pid != 0}, {"connected", it->second->status.connected}};
}
}
