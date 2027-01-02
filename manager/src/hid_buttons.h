#pragma once
#include "control_socket.h"
#include "device_store.h"
#include <boost/asio/io_context.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <linux/input.h>

namespace manager {
std::string hid_command(const input_event&, const PlayerStatusKv&);
bool hid_matches_output(const AudioSnapshot&, const std::string& key, const std::string& device);
bool matches_usb_input(const Identity&, const std::filesystem::path& event,
                       const std::filesystem::path& sound = "/sys/class/sound");

class HidButtons : public std::enable_shared_from_this<HidButtons> {
public:
    struct OpenResult {
        int fd = -1;
        std::string path;
        int error = 0;
    };
    using Open = std::function<OpenResult()>;
    using Target = std::function<std::filesystem::path()>;
    using Connection = std::function<void(const std::string&, int)>;
    HidButtons(boost::asio::io_context&, Open, Target, Connection,
               std::chrono::milliseconds retry = std::chrono::seconds(3));
    static OpenResult open_device(const Identity&);
    void start();
    void stop();
    bool connected() const { return input_.is_open(); }
private:
    boost::asio::awaitable<void> run();
    boost::asio::posix::stream_descriptor input_;
    boost::asio::steady_timer timer_;
    Open open_;
    Target target_;
    Connection connection_;
    std::chrono::milliseconds retry_;
    std::string failed_path_;
    int open_error_{};
    bool stopped_{};
};
}
