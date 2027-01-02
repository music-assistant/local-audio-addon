#include "hid_buttons.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace manager {
namespace asio = boost::asio;
namespace fs = std::filesystem;
using asio::use_awaitable;

static bool pressed(const input_event& event) {
    if (event.type != EV_KEY) return false;
    if (event.code == KEY_MUTE) return event.value == 1;
    return (event.code == KEY_VOLUMEUP || event.code == KEY_VOLUMEDOWN) &&
           (event.value == 1 || event.value == 2);
}

std::string hid_command(const input_event& event, const PlayerStatusKv& status) {
    if (!pressed(event)) return {};
    if (event.code == KEY_MUTE) return status.player_muted ? "player-mute off" : "player-mute on";
    if (!status.player_volume) return {};
    int volume = std::clamp<int64_t>(*status.player_volume, 0, 100);
    return "player-vol " + std::to_string(std::clamp(
        volume + (event.code == KEY_VOLUMEUP ? 5 : -5), 0, 100));
}

bool hid_matches_output(const AudioSnapshot& audio, const std::string& key, const std::string& device) {
    // A promoted player without an explicit device follows Pulse's default by name.
    const auto& name = device.empty() ? audio.default_sink : device;
    if (name.empty()) return false;
    for (const auto& sink : audio.sinks) {
        auto sink_key = sink_id(audio, sink).key;
        if (sink.name == name || (!device.empty() && sink_key == device)) return sink_key == key;
    }
    return false;
}

static std::string attribute(const fs::path& path) {
    std::ifstream file(path);
    std::string value;
    std::getline(file, value);
    return value;
}

static bool same_hex(std::string value, std::string other) {
    auto lower = [](unsigned char c) { return std::tolower(c); };
    std::ranges::transform(value, value.begin(), lower);
    std::ranges::transform(other, other.begin(), lower);
    return value.empty() || value == other;
}

bool matches_usb_input(const Identity& id, const fs::path& event, const fs::path& sound) {
    if (id.bus_type != "usb") return false;
    std::error_code ec;
    auto usb = fs::canonical(event / "device", ec);
    if (ec) return false;
    while (usb != usb.root_path() && !fs::exists(usb / "idVendor", ec)) usb = usb.parent_path();
    auto vendor = attribute(usb / "idVendor"), product = attribute(usb / "idProduct");
    auto get = [&](const char* key) { return property(id.identifiers, key); };
    if (vendor.empty() || product.empty() || !same_hex(get("device.vendor.id"), vendor) ||
        !same_hex(get("device.product.id"), product)) return false;
    auto serial = attribute(usb / "serial"), expected = get("device.serial");
    // Pulse may expose udev's manufacturer_model_serial rather than the raw serial.
    bool by_serial = !serial.empty() && !expected.empty();
    if (by_serial && expected != serial && !expected.ends_with("_" + serial)) return false;

    // ALSA and HID interfaces are siblings under the same physical USB device.
    if (auto card = get("alsa.card"); !card.empty() && card.find_first_not_of("0123456789") == card.npos) {
        auto audio = fs::canonical(sound / ("card" + card) / "device", ec);
        if (!ec) return audio.parent_path() == usb;
    }
    auto path = get("device.bus_path");
    auto marker = path.rfind("-usb-");
    if (marker == path.npos)
        return by_serial && !get("device.vendor.id").empty() && !get("device.product.id").empty();
    // ID_PATH e.g. pci-0000:00:14.0-usb-0:2.3:1.0; the interface suffix differs.
    auto port = path.find(':', marker + 5);
    if (port == path.npos) return false;
    auto ports = path.substr(port + 1, path.find(':', port + 1) - port - 1);
    if (!usb.filename().string().ends_with("-" + ports)) return false;
    auto controller = path.substr(0, marker);
    if (controller.starts_with("pci-")) controller.erase(0, 4);
    else if (controller.starts_with("platform-")) controller.erase(0, 9);
    return std::ranges::find(usb, fs::path(controller)) != usb.end();
}

static bool supports_buttons(int fd) {
    constexpr size_t bits = sizeof(unsigned long) * 8;
    unsigned long keys[KEY_MAX / bits + 1]{};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0) return false;
    for (int key : {KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_MUTE})
        if (keys[key / bits] & (1UL << (key % bits))) return true;
    return false;
}

HidButtons::OpenResult HidButtons::open_device(const Identity& id) {
    OpenResult failure;
    std::error_code ec;
    fs::directory_iterator it("/sys/class/input", ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        auto event = it->path();
        auto name = event.filename().string();
        if (!name.starts_with("event") || !matches_usb_input(id, event)) continue;
        auto path = "/dev/input/" + name;
        int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            int error = errno;
            if (!failure.error || path < failure.path) failure = {-1, path, error};
            continue;
        }
        struct stat info{};
        // Revalidate after open: event numbers can be recycled during hotplug.
        if (fstat(fd, &info) == 0 && S_ISCHR(info.st_mode) && supports_buttons(fd) &&
            attribute(event / "dev") == std::to_string(major(info.st_rdev)) + ":" +
                                        std::to_string(minor(info.st_rdev)) &&
            matches_usb_input(id, event)) return {fd, path};
        ::close(fd);
    }
    return failure;
}

HidButtons::HidButtons(asio::io_context& io, Open open, Target target, Connection connection,
                       std::chrono::milliseconds retry)
    : input_(io), timer_(io), open_(std::move(open)), target_(std::move(target)),
      connection_(std::move(connection)), retry_(retry) {}

void HidButtons::start() {
    asio::co_spawn(input_.get_executor(), run(), [self = shared_from_this()](std::exception_ptr) {
        self->stop();
    });
}

void HidButtons::stop() {
    stopped_ = true;
    boost::system::error_code ec;
    if (connected() || open_error_) {
        if (connected()) input_.close(ec);
        open_error_ = 0;
        connection_({}, 0);
    }
    timer_.cancel();
}

asio::awaitable<void> HidButtons::run() {
    while (!stopped_) {
        boost::system::error_code ec;
        auto [fd, path, error] = open_();
        if (fd >= 0) {
            input_.assign(fd, ec);
            if (ec) {
                ::close(fd);
                error = ec.value();
            }
        }
        if (connected() || error != open_error_ || path != failed_path_) {
            failed_path_ = error ? path : "";
            open_error_ = error;
            connection_(path, error);
        }
        while (connected() && !stopped_) {
            input_event event{};
            co_await asio::async_read(input_, asio::buffer(&event, sizeof(event)),
                                      asio::redirect_error(use_awaitable, ec));
            if (ec || stopped_) break;
            if (!pressed(event)) continue;
            auto socket = target_();
            if (socket.empty()) continue;
            // Serialize read/modify/write, including repeat frames, against fresh CLI state.
            try {
                auto status = co_await ControlSocket::query_status_kv(socket);
                auto command = hid_command(event, status);
                if (!stopped_ && !command.empty() && socket == target_())
                    co_await ControlSocket::send_command(socket, command);
            } catch (const ControlError&) {
                // Player may be restarting independently of the input device.
            }
        }
        if (connected()) {
            input_.close(ec);
            connection_({}, 0);
        }
        if (stopped_) break;
        timer_.expires_after(retry_);
        co_await timer_.async_wait(asio::redirect_error(use_awaitable, ec));
    }
}
}
