#include "process_supervisor.h"
#include <boost/asio/bind_cancellation_slot.hpp>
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

std::chrono::seconds CrashBackoff::next(std::chrono::steady_clock::duration uptime) {
    if (uptime >= 60s) delay = 5s;
    auto wait = delay;
    delay = std::min(60s, delay * 2);
    return wait;
}

struct ProcessSupervisor::Child : std::enable_shared_from_this<Child> {
    ManagedProcessSpec spec;
    Pipe out, err;
    asio::steady_timer restart, poll, drain;
    CrashBackoff backoff;
    std::chrono::steady_clock::time_point started;
    bool removing{};
    pid_t pid{};
    std::optional<int> exit_code;
    bool signaled{};
    PlayerStatusKv status;
    unsigned pipes{};
    bool querying{};
    asio::cancellation_signal cancel;
    std::chrono::steady_clock::time_point retry_watch{};
    std::chrono::seconds watch_delay{1};

    void cancel_status() {
        poll.cancel();
        cancel.emit(asio::cancellation_type::terminal);
    }

    void publish(PlayerStatusKv next) {
        status = std::move(next);
        if (spec.on_status) spec.on_status(status);
        if (status.paired_servers.value_or(0) > 0) {
            auto& args = spec.args;
            auto it = std::find(args.begin(), args.end(), "--pairing-token-endpoint");
            if (it != args.end() && it + 1 != args.end()) args.erase(it, it + 2);
        }
    }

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

static bool has_url_userinfo(std::string_view line) {
    for (auto pos = line.find("://"); pos != line.npos; pos = line.find("://", pos + 3)) {
        auto end = line.find_first_of("@/?# \t\r\n<>\"", pos + 3);
        if (end != line.npos && line[end] == '@') return true;
    }
    return false;
}

static asio::awaitable<void> capture(Pipe& pipe, LogStore& logs, std::string name,
                                     bool redact_pairing_stderr) {
    std::string buffer;
    boost::system::error_code ec;
    do {
        auto n = co_await asio::async_read_until(pipe, asio::dynamic_buffer(buffer, 65536),
            '\n', asio::redirect_error(asio::use_awaitable, ec));
        if (ec == asio::error::not_found) ec.clear();
        if (buffer.empty()) break;
        auto line = buffer.substr(0, n ? n - 1 : buffer.size());
        buffer.erase(0, n ? n : buffer.size());
        auto lower = line;
        for (auto& c : lower) c = std::tolower(static_cast<unsigned char>(c));
        const bool pairing = lower.find("pairing code") != line.npos ||
            lower.find("pairing_code") != line.npos || lower.find("token") != line.npos;
        const bool player_notice = lower.find("no server is paired yet. pairing token") != line.npos ||
            lower.find("pairing token,") != line.npos ||
            lower.find("pairing code:") != line.npos ||
            lower.find("serving the pairing token on http://") != line.npos;
        const bool sensitive = lower.find("psk") != line.npos ||
            lower.find("pin:") != line.npos || lower.find("pin=") != line.npos ||
            lower.starts_with("pin ") || lower.find(" pin ") != line.npos ||
            lower.find("secret") != line.npos || lower.find("password") != line.npos ||
            has_url_userinfo(line);
        constexpr auto omitted = "[pairing credentials omitted]";
        // Only player admins pair by hand from the container log. Line-in codes
        // belong exclusively on the pending, no-store line-in response.
        if (sensitive || (pairing && (redact_pairing_stderr || !player_notice))) line = omitted;
        std::cerr << line << '\n';
        if (pairing) line = omitted;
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
    auto child = std::make_shared<Child>(io_, std::move(spec));
    spawn(*child);
    children_.emplace(id, std::move(child));
}

asio::awaitable<void> ProcessSupervisor::stop(std::string id) {
    if (!children_.contains(id)) co_return;
    auto child = children_.at(id);
    child->removing = true;
    child->restart.cancel();
    child->cancel_status();
    if (child->pid) kill(child->pid, SIGTERM);
    asio::steady_timer wait(io_);
    auto deadline = std::chrono::steady_clock::now() + 1500ms;
    while (child->pid || child->pipes) {
        wait.expires_after(10ms);
        co_await wait.async_wait(asio::use_awaitable);
        if (child->pid && std::chrono::steady_clock::now() >= deadline)
            kill(child->pid, SIGKILL);
    }
    if (auto it = children_.find(id); it != children_.end() && it->second == child)
        children_.erase(it);
}

void ProcessSupervisor::spawn(Child& child) {
    Pipe out(io_, open_pipe(child.out));
    Pipe err(io_, open_pipe(child.err));
    auto pid = fork();
    if (pid < 0) throw std::system_error(errno, std::generic_category(), "fork");
    if (!pid) launch(child.spec, out.native_handle(), err.native_handle());
    child.pid = pid;
    child.started = std::chrono::steady_clock::now();
    child.querying = false;
    child.retry_watch = {};
    child.watch_delay = 1s;
    child.pipes = 2;
    child.status = {};
    const auto& source = child.spec.restart_policy == RestartPolicy::ExponentialBackoff
        ? child.spec.id : child.spec.name;
    for (auto pipe : {&child.out, &child.err}) {
        asio::co_spawn(io_, capture(*pipe, *logs_, source, child.spec.redact_pairing_stderr),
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
                child.cancel_status();
                child.status.connected = false;
                if (!child.pipes) finished(child);
                else {
                    // Hooks may have inherited the write ends. Don't wait forever for EOF.
                    child.drain.expires_after(100ms);
                    child.drain.async_wait([ptr](boost::system::error_code ec) {
                        if (!ec) {
                            ptr->out.close();
                            ptr->err.close();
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
    if (child.removing) return;
    if (child.spec.restart_policy == RestartPolicy::ExitOnFailure) {
        if (!child.signaled) {
            result_ = *child.exit_code;
            return stop_all();
        }
        // Match s6: a signal restarts the player, a configuration error does not.
        child.restart.expires_after(1s);
    } else {
        child.restart.expires_after(child.backoff.next(std::chrono::steady_clock::now() - child.started));
    }
    child.restart.async_wait([this, ptr = child.shared_from_this()](boost::system::error_code ec) {
        if (!ec && !stopping_ && !ptr->removing) spawn(*ptr);
    });
}

void ProcessSupervisor::stop_all() {
    if (stopping_) return;
    stopping_ = true;
    for (auto& [id, child] : children_) {
        child->restart.cancel();
        child->cancel_status();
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
    if (stopping_ || child.removing || !child.pid || child.querying || child.spec.control_socket.empty()) return;
    child.poll.expires_after(delay);
    child.poll.async_wait([this, ptr = child.shared_from_this()](boost::system::error_code ec) {
        auto& child = *ptr;
        if (ec || stopping_ || child.removing || !child.pid || child.querying) return;
        child.querying = true;
        auto active = [this, ptr, pid = child.pid] {
            return ptr->pid == pid && !stopping_ && !ptr->removing;
        };
        auto slot = child.cancel.slot();
        if (std::chrono::steady_clock::now() >= child.retry_watch) {
            auto update = [active, ptr](PlayerStatusKv status) {
                if (active()) ptr->publish(std::move(status));
            };
            asio::co_spawn(io_, ControlSocket::watch(child.spec.control_socket, update),
                asio::bind_cancellation_slot(slot, [this, active, ptr](std::exception_ptr error) {
                    if (!active()) return;
                    ptr->querying = false;
                    ptr->retry_watch = std::chrono::steady_clock::now() + ptr->watch_delay;
                    ptr->watch_delay = std::min(60s, ptr->watch_delay * 2);
                    try {
                        if (error) std::rethrow_exception(error);
                    } catch (const ControlError& e) {
                        if (e.kind == ControlError::rejected)
                            ptr->retry_watch = std::chrono::steady_clock::time_point::max();
                    }
                    poll(*ptr, 0ms);
                }));
            return;
        }
        asio::co_spawn(io_, ControlSocket::query_status_kv(child.spec.control_socket),
            asio::bind_cancellation_slot(slot, [this, active, ptr](std::exception_ptr error,
                                                                   PlayerStatusKv status) {
                if (!active()) return;
                ptr->querying = false;
                if (!error) ptr->publish(std::move(status));
                else ptr->status.connected = false;
                poll(*ptr, viewers_ || ptr->spec.on_status ? 1s : 5s);
            }));
    });
}

bool ProcessSupervisor::playing(const std::string& id) const {
    auto it = children_.find(id);
    if (it == children_.end() || !it->second->pid) return false;
    const auto& status = it->second->status;
    if (!status.connected) return false;
    if (status.state.empty() || status.state == "unknown") return status.streaming;
    return status.state == "playing" || status.state.starts_with("playing (speed ");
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
