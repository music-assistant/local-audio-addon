#include "trigger_events.h"
#include "instances.h"
#include <sys/stat.h>

namespace manager {
using Datagram = boost::asio::local::datagram_protocol;

TriggerEvents::TriggerEvents(boost::asio::io_context& io, std::filesystem::path path,
                             std::optional<uid_t> uid, Callback callback)
    : socket_(io, Datagram()), path_(std::move(path)), callback_(std::move(callback)) {
    std::filesystem::create_directories(path_.parent_path());
    std::filesystem::remove(path_);
    socket_.bind(Datagram::endpoint(path_.string()));
    if (chmod(path_.c_str(), 0600) || (uid && chown(path_.c_str(), *uid, -1)))
        throw std::system_error(errno, std::generic_category(), "trigger socket");
}

TriggerEvents::~TriggerEvents() { close(); }

void TriggerEvents::close() {
    if (!socket_.is_open()) return;
    boost::system::error_code ec;
    socket_.close(ec);
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
}

void TriggerEvents::listen() {
    socket_.async_receive(boost::asio::buffer(buffer_),
        [self = shared_from_this()](boost::system::error_code ec, size_t size) {
            if (!self->socket_.is_open()) return;
            if (!ec && size < self->buffer_.size()) {
                std::string message(self->buffer_.data(), size);
                auto pos = message.find(' ');
                auto id = message.substr(0, pos);
                if (pos != message.npos && valid_id(id)) {
                    auto event = message.substr(pos + 1);
                    if (event == "start" || event == "stop")
                        self->callback_(id, event == "start");
                }
            }
            if (self->socket_.is_open()) self->listen();
        });
}

void TriggerEvents::send(const std::filesystem::path& path, std::string id, std::string event) {
    boost::asio::io_context io;
    Datagram::socket socket(io, Datagram());
    socket.non_blocking(true);
    socket.send_to(boost::asio::buffer(id + " " + event), Datagram::endpoint(path.string()));
}
}
