#include "http_server.h"
#include "diagnostics.h"
#include "embedded_assets.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <charconv>
#include <exception>
#include <fstream>
#include <unistd.h>

namespace manager {
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ws = beast::websocket;
using asio::ip::tcp;
using asio::use_awaitable;
using nlohmann::json;
using namespace std::chrono_literals;

bool IngressGuard::allows(const asio::ip::address& peer) {
    if (peer.is_v6() && peer.to_v6().is_v4_mapped())
        return allows(asio::ip::make_address_v4(asio::ip::v4_mapped, peer.to_v6()));
    return peer == asio::ip::address_v4::loopback() || peer == asio::ip::address_v6::loopback()
        || peer == asio::ip::make_address_v4("172.30.32.2");
}

static json access_status(bool required, bool authenticated) {
    return {{"read_only", !authenticated}, {"auth_required", required}, {"authenticated", authenticated}};
}

json HttpServer::status(bool authenticated) const {
    uint64_t total{}, resident{};
    std::ifstream("/proc/self/statm") >> total >> resident;
    auto uptime = std::chrono::steady_clock::now() - started_;
    json result{{"version", MANAGER_VERSION},
            {"mode", advanced_.mode()},
            {"startup", advanced_.startup()},
            {"mqtt", mqtt_.status()},
            {"triggers", advanced_.trigger_state()},
            {"triggers_ready", advanced_.triggers_ready()},
            {"trigger_error", advanced_.trigger_error()},
            {"startup_error", advanced_.startup_error()},
            {"players_count", advanced_.player_count()},
            {"basic_player", basic_mode() ? supervisor_->basic_summary() : json(nullptr)},
            {"uptime_seconds", uptime / 1s}, {"rss_bytes", resident * sysconf(_SC_PAGESIZE)},
            {"mock_hardware", config_.mock_hardware}};
    result.update(access_status(config_.token_required(), authenticated));
    return result;
}

static std::string decode(std::string_view value) {
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%') {
            unsigned byte{};
            auto start = value.data() + i + 1;
            if (value.size() - i < 3 || std::from_chars(start, start + 2, byte, 16).ptr != start + 2)
                throw std::invalid_argument("Bad escape");
            result += static_cast<char>(byte);
            i += 2;
        } else result += value[i] == '+' ? ' ' : value[i];
    }
    return result;
}

static LogFilter parse_query(std::string_view query) {
    LogFilter filter;
    while (!query.empty()) {
        auto next = query.find('&');
        auto pair = query.substr(0, next);
        auto eq = pair.find('=');
        if (eq == pair.npos) throw std::invalid_argument("Missing value");
        auto key = pair.substr(0, eq);
        auto value = decode(pair.substr(eq + 1));
        if (key == "level") filter.level = value;
        if (key == "category") filter.category = value;
        if (key == "search") filter.search = value;
        if (key == "limit") {
            auto end = value.data() + value.size();
            auto parsed = std::from_chars(value.data(), end, filter.limit);
            if (parsed.ec != std::errc{} || parsed.ptr != end)
                throw std::invalid_argument("Bad limit");
        }
        if (next == query.npos) break;
        query.remove_prefix(next + 1);
    }
    return filter;
}

class Stream : public std::enable_shared_from_this<Stream> {
    ws::stream<beast::tcp_stream> socket_;
    asio::steady_timer timer_{socket_.get_executor()};
    HttpServer& server_;
    std::function<bool()> authenticated_;
    std::shared_ptr<LogStore> logs_;
    size_t subscription_{};
    std::weak_ptr<ProcessSupervisor> viewer_;
    LogFilter filter_;
    std::deque<std::string> pending_;

    void send(const json& value) {
        if (pending_.size() >= 64) {
            beast::get_lowest_layer(socket_).close();
            return;
        }
        pending_.push_back(value.dump(-1, ' ', false, json::error_handler_t::replace));
        if (pending_.size() == 1) write();
    }

    void write() {
        socket_.async_write(asio::buffer(pending_.front()),
            [self = shared_from_this()](beast::error_code ec, size_t) {
                if (ec) return;
                self->pending_.pop_front();
                if (!self->pending_.empty()) self->write();
            });
    }

    void snapshot() {
        auto status = server_.status(authenticated_());
        status["players"] = server_.players();
        send(status);
        timer_.expires_after(1s);
        timer_.async_wait([weak = weak_from_this()](beast::error_code ec) {
            if (auto self = weak.lock(); self && !ec) self->snapshot();
        });
    }

public:
    void progress() { snapshot(); }
    void devices_changed() { send({{"type", "devices_changed"}}); }

    Stream(beast::tcp_stream socket, HttpServer& server, std::shared_ptr<LogStore> logs,
           std::function<bool()> authenticated)
        : socket_(std::move(socket)), server_(server), authenticated_(std::move(authenticated)),
          logs_(std::move(logs)) {}
    ~Stream() {
        if (auto supervisor = viewer_.lock()) supervisor->status_client(false);
        if (subscription_) logs_->unsubscribe(subscription_);
    }

    asio::awaitable<void> run(const http::request<http::string_body>& request, bool status,
                              const std::shared_ptr<ProcessSupervisor>& supervisor,
                              std::vector<std::weak_ptr<Stream>>& viewers) {
        socket_.set_option(ws::stream_base::timeout::suggested(beast::role_type::server));
        socket_.read_message_max(4096);
        co_await socket_.async_accept(request, use_awaitable);
        if (status) {
            std::erase_if(viewers, [](auto& viewer) { return viewer.expired(); });
            viewers.push_back(weak_from_this());
            if (supervisor) {
                viewer_ = supervisor;
                supervisor->status_client(true);
            }
            snapshot();
        }
        else {
            auto executor = socket_.get_executor();
            subscription_ = logs_->subscribe([weak = weak_from_this(), executor](const LogEntry& entry) {
                asio::post(executor, [weak, entry] {
                    if (auto s = weak.lock(); s && s->filter_.matches(entry)) s->send(entry);
                });
            });
            send(logs_->recent({{}, {}, {}, 100}));
        }
        beast::flat_buffer buffer;
        for (;;) {
            co_await socket_.async_read(buffer, use_awaitable);
            if (!status) {
                auto msg = json::parse(beast::buffers_to_string(buffer.data()), nullptr, false);
                if (!msg.is_object()) co_return;
                filter_ = {msg.value("level", ""), msg.value("category", ""), msg.value("search", "")};
                send({{"type", "subscribed"}});
            }
            buffer.consume(buffer.size());
        }
    }
};

HttpServer::HttpServer(asio::io_context& io, ConfigPaths config, std::shared_ptr<LogStore> logs,
                       std::shared_ptr<ProcessSupervisor> supervisor)
    : config_(std::move(config)), auth_(config_), logs_(std::move(logs)),
      supervisor_(supervisor ? std::move(supervisor) :
                  std::make_shared<ProcessSupervisor>(io, logs_, [](int) {})),
      acceptor_(io, {asio::ip::make_address(config_.host), config_.port}),
      advanced_(io, config_, *supervisor_, audio_worker_, audio_, logs_),
      mqtt_(io, [this](const MqttTopics& topics) {
          json state{{"mode", advanced_.mode()}, {"ingress_only", config_.ingress_only},
                     {"read_only", !config_.writable()},
                     {"mock_hardware", config_.mock_hardware},
                     {"ready", basic_mode() || advanced_.triggers_ready()}, {"triggers", advanced_.trigger_state()}};
          return discover(topics, state, players());
      }, [this](MqttCommand cmd) {
          if (config_.writable()) advanced_.enqueue_mqtt(std::move(cmd));
      }) {
    auto notify = [this, &io, viewers = viewers_](bool hardware) {
        asio::post(io, [this, viewers, hardware] {
            advanced_.changed(hardware);
            for (auto& viewer : *viewers)
                if (auto stream = viewer.lock()) stream->devices_changed();
        });
    };
    // Queue initialization before accepting requests: even the initial connection can block.
    asio::post(audio_worker_, [this, notify] {
        auto backend = config_.mock_hardware ? std::make_unique<MockAudioBackend>()
            : pulse_backend(audio_worker_, logs_, [notify] { notify(true); });
        audio_.emplace(config_.config(), std::move(backend), config_.mock_hardware,
                       [notify] { notify(false); }, logs_, config_.default_pa);
    });
    advanced_.start([viewers = viewers_] {
        for (auto& viewer : *viewers)
            if (auto stream = viewer.lock()) stream->progress();
    });
    mqtt_.reload(config_.config().parent_path() / "mqtt.yaml");
    accept();
}

HttpServer::~HttpServer() {
    audio_worker_.stop();
    audio_worker_.join();
}

asio::awaitable<AudioResponse> HttpServer::audio_request(std::string_view method,
                                                        std::string path, std::string_view body) {
    co_return audio_->request(method, path, body);
}

static void report_session_error(LogStore& logs, std::exception_ptr error) {
    if (!error) return;
    try {
        std::rethrow_exception(error);
    } catch (const boost::system::system_error& e) {
        const auto ec = e.code();
        if (ec == http::error::end_of_stream || ec == ws::error::closed ||
            ec == asio::error::eof || ec == asio::error::connection_reset ||
            ec == asio::error::broken_pipe || ec == asio::error::operation_aborted ||
            ec == beast::error::timeout || ec == asio::error::timed_out)
            return;
        logs.append({{}, "warn", "http", "manager", e.what()});
    } catch (const std::exception& e) {
        logs.append({{}, "error", "http", "manager", e.what()});
    } catch (...) {
        logs.append({{}, "error", "http", "manager", "Unknown session exception"});
    }
}

void HttpServer::accept() {
    acceptor_.async_accept([this](beast::error_code ec, tcp::socket socket) {
        if (!ec) {
            asio::co_spawn(acceptor_.get_executor(), serve(std::move(socket)),
                [logs = logs_](std::exception_ptr error) { report_session_error(*logs, error); });
        }
        if (acceptor_.is_open()) accept();
    });
}

asio::awaitable<void> HttpServer::serve(tcp::socket socket) {
    beast::error_code ec;
    const auto peer = socket.remote_endpoint(ec);
    if (ec) co_return;
    const bool forbidden = config_.ingress_only && !IngressGuard::allows(peer.address());
    beast::tcp_stream stream(std::move(socket));
    beast::flat_buffer buffer;
    for (;;) {
        stream.expires_after(15s);
        http::request<http::string_body> request;
        co_await http::async_read(stream, buffer, request, use_awaitable);
        http::response<http::string_body> response(http::status::ok, request.version());
        response.keep_alive(request.keep_alive() && !forbidden);
        response.set(http::field::content_type, "application/json");
        std::string_view target(request.target());
        auto split = target.find('?');
        auto path = target.substr(0, split);
        auto method = request.method();
        const bool required = config_.token_required();
        std::string_view authorization = request[http::field::authorization];
        std::string_view cookies = request[http::field::cookie];
        const bool bearer = required && authorization.starts_with("Bearer ") &&
                            auth_.verify(authorization.substr(7));
        // A local listener may also receive browser requests for a rebound external hostname.
        std::string host(request[http::field::host]);
        auto hostname = host.substr(0, host.find(':', host.starts_with("[::1]") ? 5 : 0));
        const bool local = config_.allow_local_admin &&
            (hostname == "127.0.0.1" || hostname == "[::1]" || hostname == "localhost");
        const bool trusted = required ? bearer : (config_.ingress_only || local);
        const bool authenticated = trusted || (required && auth_.session(cookies));
        auto denied = required ? http::status::unauthorized : http::status::forbidden;
        const bool mutation = method != http::verb::get;
        std::string_view origin = request[http::field::origin];
        const bool cross_origin = !origin.empty() && origin != "http://" + host && origin != "https://" + host;
        if (forbidden || (!config_.ingress_only && mutation && cross_origin && !bearer))
            response.result(http::status::forbidden);
        else if (required && path == "/api/auth/login" && method == http::verb::post) {
            auto body = json::parse(request.body(), nullptr, false);
            if (!body.contains("token") || !body["token"].is_string() ||
                !auth_.verify(body["token"].get_ref<const std::string&>()))
                response.result(http::status::unauthorized);
            else {
                response.set(http::field::set_cookie, auth_.login());
                response.body() = access_status(true, true).dump();
            }
            response.set(http::field::cache_control, "no-store");
        } else if (!authenticated && (mutation || path.starts_with("/api/diagnostics/")))
            response.result(denied);
        else if (required && path == "/api/auth/logout" && method == http::verb::post) {
            response.set(http::field::set_cookie, auth_.logout(cookies));
            response.set(http::field::cache_control, "no-store");
            response.body() = access_status(true, false).dump();
        } else if ((path == "/api/status" || path == "/api/auth/status") && !mutation) {
            response.set(http::field::cache_control, "no-store");
            response.body() = (path == "/api/status" ? status(authenticated) :
                               access_status(required, authenticated)).dump();
        } else if (path == "/api/logs" && method == http::verb::delete_) {
            logs_->clear();
            response.body() = "{}";
        } else if (path == "/api/mqtt/status") {
            if (method != http::verb::get) response.result(http::status::method_not_allowed);
            else response.body() = mqtt_.status().dump();
        } else if (path == "/api/settings" || path == "/api/mqtt" ||
                 path.starts_with("/api/mode/") || path == "/api/players" ||
                 path.starts_with("/api/players/") || path == "/api/line-ins" ||
                 path.starts_with("/api/line-ins/") || path == "/api/triggers" ||
                 path.starts_with("/api/triggers/")) {
            try {
                auto result = co_await advanced_.request(std::string(request.method_string()),
                    path.starts_with("/api/triggers/") ? decode(path) : std::string(path),
                    split == target.npos ? "" : decode(target.substr(split + 1)),
                    request.body(), authenticated);
                if (result.status == 200 && ((path == "/api/mqtt" && method == http::verb::put) ||
                                              path == "/api/mode/reset"))
                    mqtt_.reload(config_.config().parent_path() / "mqtt.yaml");
                response.result(result.status);
                if (result.no_store) response.set(http::field::cache_control, "no-store");
                response.body() = result.body.dump(-1, ' ', false, json::error_handler_t::replace);
            } catch (const std::invalid_argument&) {
                response.result(http::status::bad_request);
            }
        } else if (path == "/api/devices" || path.starts_with("/api/devices/") ||
                 path == "/api/sinks" || path.starts_with("/api/sinks/") ||
                 path == "/api/cards" || path.starts_with("/api/cards/")) {
            try {
                auto decoded = decode(path);
                AudioResponse result{static_cast<unsigned>(denied)};
                if (authenticated || decoded != "/api/sinks/import/scan")
                    result = co_await asio::co_spawn(audio_worker_,
                        audio_request(request.method_string(), std::move(decoded), request.body()), use_awaitable);
                if (method == http::verb::delete_ && result.status == 200 && path.starts_with("/api/sinks/")) {
                    try {
                        co_await advanced_.remove_sink(result.body.at("names").at(0).get<std::string>());
                    } catch (const std::exception&) {
                        result = {503, {{"error", "Sink deleted but trigger settings could not be saved"}}};
                    }
                }
                response.result(result.status);
                response.body() = result.body.dump(-1, ' ', false, json::error_handler_t::replace);
            } catch (const std::invalid_argument&) {
                response.result(http::status::bad_request);
            }
        } else if (request.method() != http::verb::get) response.result(http::status::method_not_allowed);
        else if (ws::is_upgrade(request) && (path == "/ws/status" || path == "/ws/logs")) {
            stream.expires_never();
            auto session = std::make_shared<Stream>(std::move(stream), *this, logs_,
                [this, trusted, cookie = std::string(cookies)] { return trusted || auth_.session(cookie); });
            co_await session->run(request, path == "/ws/status", supervisor_, *viewers_);
            co_return;
        } else if (path == "/api/health" || path == "/api/health/live" || path == "/api/health/ready")
            response.body() = R"({"status":"ok"})";
        else if (path == "/api/startup") response.body() = advanced_.startup().dump();
        else if (path == "/api/logs/download") {
            response.set(http::field::content_type, "text/plain; charset=utf-8");
            response.set(http::field::content_disposition, "attachment; filename=\"manager.log\"");
            response.set(http::field::cache_control, "no-store");
            response.body() = co_await asio::co_spawn(audio_worker_, download_logs(logs_), use_awaitable);
        } else if (path == "/api/diagnostics/stream" || path == "/api/diagnostics/download") {
            const bool events = path.ends_with("/stream");
            response.set(http::field::cache_control, "no-store");
            if (events) {
                response.set(http::field::content_type, "text/event-stream");
                response.set("X-Accel-Buffering", "no");
                response.chunked(true);
                http::response_serializer<http::string_body> header(response);
                co_await http::async_write_header(stream, header, use_awaitable);
            } else response.set(http::field::content_disposition, "attachment; filename=\"diagnostics.json\"");
            if (!events && split != target.npos) {
                response.result(http::status::not_found);
                for (auto& [id, body] : exports_) {
                    if (target.substr(split + 1) != "id=" + id) continue;
                    response.result(http::status::ok);
                    response.body() = body;
                    break;
                }
            } else {
                Diagnostics report{players(), (std::chrono::steady_clock::now() - started_) / 1s, {}, {},
                                   advanced_.trigger_state()};
                std::string body;
                for (size_t phase = 1; phase <= Diagnostics::phases.size(); ++phase) {
                    body = co_await asio::co_spawn(audio_worker_,
                        report.collect(phase, config_, audio_), use_awaitable);
                    if (events) {
                        json progress = {{"phase", phase}, {"name", Diagnostics::phases[phase - 1]}};
                        auto frame = "event: progress\ndata: " + progress.dump() + "\n\n";
                        co_await asio::async_write(stream, http::make_chunk(asio::buffer(frame)), use_awaitable);
                    }
                }
                if (events) {
                    // Keep concurrent dialogs independent without accumulating unbounded snapshots.
                    if (exports_.size() == 4) exports_.pop_front();
                    exports_.emplace_back(new_guid(), std::move(body));
                    json done = {{"id", exports_.back().first}};
                    auto frame = "event: complete\ndata: " + done.dump() + "\n\n";
                    co_await asio::async_write(stream, http::make_chunk(asio::buffer(frame)), use_awaitable);
                    co_await asio::async_write(stream, http::make_chunk_last(), use_awaitable);
                    if (!response.keep_alive()) co_return;
                    continue;
                }
                response.body() = std::move(body);
            }
        } else if (path == "/api/logs") {
            try {
                auto query = split == target.npos ? std::string_view{} : target.substr(split + 1);
                response.body() = json(logs_->recent(parse_query(query)))
                                      .dump(-1, ' ', false, json::error_handler_t::replace);
            } catch (const std::invalid_argument&) {
                response.result(http::status::bad_request);
            }
        } else if (path == "/api" || path.starts_with("/api/") || path.starts_with("/ws/"))
            response.result(http::status::not_found);
        else if (const auto* asset = asset_for(path)) {
            response.set(http::field::content_type, asset->type);
            response.set(http::field::content_encoding, "gzip");
            response.set(http::field::etag, asset->etag);
            if (request[http::field::if_none_match] == asset->etag)
                response.result(http::status::not_modified);
            else response.body().assign(reinterpret_cast<const char*>(asset->bytes.data()), asset->bytes.size());
        } else response.result(http::status::not_found);
        response.prepare_payload();
        co_await http::async_write(stream, response, use_awaitable);
        if (!response.keep_alive()) co_return;
    }
}
}
