#include "hardware.h"
#include <hidapi/hidapi.h>
#include <libftdi1/ftdi.h>
#include <libusb-1.0/libusb.h>
#include <linux/gpio.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

namespace manager::triggers {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {
void check_channel(int channel, int count) {
    if (channel < 1 || channel > count) throw std::invalid_argument("Invalid relay channel");
}

std::string hex_byte(uint8_t byte) {
    constexpr char digits[] = "0123456789ABCDEF";
    return {digits[byte >> 4], digits[byte & 15]};
}

std::string port_hash(std::string_view path) {
    uint32_t hash = 2166136261u;
    for (unsigned char ch : path) hash = (hash ^ ch) * 16777619u;
    return hex_byte(hash >> 24) + hex_byte(hash >> 16) + hex_byte(hash >> 8) + hex_byte(hash);
}

std::string modbus_frame(std::initializer_list<uint8_t> bytes) {
    std::string frame = ":";
    uint8_t lrc = 0;
    for (auto byte : bytes) {
        frame += hex_byte(byte);
        lrc -= byte;
    }
    return frame + hex_byte(lrc) + "\r\n";
}
}

namespace protocol {
uint8_t ftdi_mask(int channels, int channel) {
    if (channels != 4 && channels != 8) throw std::invalid_argument("Invalid FTDI board size");
    check_channel(channel, channels);
    // The Ro4 uses D1, D3, D5 and D7 rather than the low nibble.
    return 1u << ((channels == 4 ? 2 : 1) * channel - 1);
}

std::string modbus_write(int channel, bool on) {
    check_channel(channel, 16);
    return modbus_frame({0xfe, 5, 0, uint8_t(channel - 1), uint8_t(on ? 0xff : 0), 0});
}

std::optional<uint16_t> modbus_status(std::string_view reply) {
    if (reply.size() != 15 || !reply.starts_with(":FE0102")) return {};
    unsigned bits{};
    auto end = reply.data() + 11;
    auto parsed = std::from_chars(reply.data() + 7, end, bits, 16);
    if (parsed.ptr != end || reply != modbus_frame({0xfe, 1, 2, uint8_t(bits >> 8), uint8_t(bits)}))
        return {};
    // Coil 1 is the low bit of the first data byte.
    return uint16_t((bits >> 8) | (bits << 8));
}

std::array<uint8_t, 4> lcus_frame(int channel, uint8_t op) {
    check_channel(channel, 16);
    return {0xa0, uint8_t(channel), op, uint8_t(0xa0 + channel + op)};
}

int lcus_channels(std::string_view reply, uint16_t& levels) {
    levels = 0;
    int count = 0;
    while (!reply.empty()) {
        auto pos = reply.find('\n');
        if (pos == reply.npos || count == 16) return 0;
        auto line = reply.substr(0, pos);
        reply.remove_prefix(pos + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        auto prefix = "CH" + std::to_string(++count) + ":";
        if (line == prefix + "ON") levels |= 1u << (count - 1);
        else if (line != prefix + "OFF") return 0;
    }
    return count;
}
}

namespace {
using Ftdi = std::unique_ptr<ftdi_context, decltype(&ftdi_free)>;

class FtdiRelayBoard final : public IRelayBoard {
    Ftdi device_{nullptr, ftdi_free};
    int channels_;
public:
    FtdiRelayBoard(Ftdi&& device, libusb_device* usb, int channels) : channels_(channels) {
        protocol::ftdi_mask(channels, 1);
        auto* ctx = device.get();
        if (ftdi_usb_open_dev(ctx, usb) < 0 ||
            ftdi_set_bitmode(ctx, channels == 4 ? 0xaa : 0xff, BITMODE_SYNCBB) < 0)
            throw FtdiError("Cannot initialize FTDI relay");
        // Until open succeeds the caller must free the device list before the USB context.
        device_ = std::move(device);
    }

    ~FtdiRelayBoard() override { ftdi_usb_close(device_.get()); }

    uint16_t initial_levels() override {
        uint8_t pins{};
        if (ftdi_read_pins(device_.get(), &pins) < 0)
            throw std::runtime_error("Cannot read FTDI relay");
        uint16_t levels{};
        for (int ch = 1; ch <= channels_; ++ch)
            if (pins & protocol::ftdi_mask(channels_, ch)) levels |= 1u << (ch - 1);
        return levels;
    }

    void set(int channel, bool on, CommandWindow window) override {
        using namespace std::chrono;
        auto timeout = duration_cast<milliseconds>(window.deadline - Clock::now());
        device_->usb_read_timeout = device_->usb_write_timeout = std::clamp(timeout, 1ms, 250ms).count();
        auto mask = protocol::ftdi_mask(channels_, channel);
        uint8_t pins{};
        if (ftdi_read_pins(device_.get(), &pins) < 0)
            throw std::runtime_error("Cannot read FTDI relay");
        pins = on ? pins | mask : pins & ~mask;
        if (ftdi_write_data(device_.get(), &pins, 1) != 1)
            throw std::runtime_error("Cannot write FTDI relay");
        // Synchronous bitbang samples one byte for each output byte.
        uint8_t sample{};
        if (ftdi_read_data(device_.get(), &sample, 1) != 1)
            throw std::runtime_error("Cannot drain FTDI relay sample");
    }
};

class HidRelayBoard final : public IRelayBoard {
    std::unique_ptr<hid_device, decltype(&hid_close)> device_;
    int channels_;
public:
    HidRelayBoard(const char* path, int channels)
        : device_(hid_open_path(path), hid_close), channels_(channels) {
        if (!device_) throw std::runtime_error("Cannot open HID relay");
    }

    uint16_t initial_levels() override {
        uint8_t report[9]{};
        if (hid_get_feature_report(device_.get(), report, sizeof report) != 9)
            throw std::runtime_error("Cannot read HID relay");
        return report[8];
    }

    void set(int channel, bool on, CommandWindow) override {
        check_channel(channel, channels_);
        uint8_t report[9]{0, uint8_t(on ? 0xff : 0xfd), uint8_t(channel)};
        if (hid_send_feature_report(device_.get(), report, sizeof report) != 9)
            throw std::runtime_error("Cannot write HID relay");
    }
};

struct Fd {
    int fd;
    explicit Fd(int value) : fd(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (fd >= 0) close(fd); }
};

class Serial {
    Fd port_;
    termios original_{};
public:
    explicit Serial(const fs::path& path)
        : port_(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW)) {
        if (port_.fd < 0 || flock(port_.fd, LOCK_EX | LOCK_NB) || tcgetattr(port_.fd, &original_))
            throw std::runtime_error("Cannot open serial relay");
        auto settings = original_;
        cfmakeraw(&settings);
        settings.c_cflag &= ~(CSTOPB | CRTSCTS);
        settings.c_cflag |= CLOCAL | CREAD;
        if (cfsetspeed(&settings, B9600) || tcsetattr(port_.fd, TCSANOW, &settings))
            throw std::runtime_error("Cannot configure serial relay");
    }
    ~Serial() { tcsetattr(port_.fd, TCSANOW, &original_); }

    void send(std::string_view command) {
        if (tcflush(port_.fd, TCIFLUSH) ||
            write(port_.fd, command.data(), command.size()) != ssize_t(command.size()))
            throw std::runtime_error("Cannot write serial relay");
    }

    std::string query(std::string_view command, Clock::time_point deadline = Clock::time_point::max()) {
        using namespace std::chrono;
        send(command);
        std::string reply;
        auto end = std::min(deadline, steady_clock::now() + milliseconds(300));
        pollfd pfd{port_.fd, POLLIN, 0};
        while (reply.size() < 256) {
            int wait = duration_cast<milliseconds>(end - steady_clock::now()).count();
            if (wait <= 0) break;
            int ready = poll(&pfd, 1, reply.empty() ? wait : std::min(wait, 40));
            if (!ready) break;
            if (ready < 0 || !(pfd.revents & POLLIN))
                throw std::runtime_error("Serial relay unavailable");
            char data[128];
            auto n = read(port_.fd, data, sizeof data);
            if (n <= 0) throw std::runtime_error("Cannot read serial relay");
            reply.append(data, n);
        }
        return reply;
    }
};

class ModbusRelayBoard final : public IRelayBoard {
    std::unique_ptr<Serial> serial_;
    uint16_t levels_;
public:
    ModbusRelayBoard(std::unique_ptr<Serial> serial, uint16_t levels)
        : serial_(std::move(serial)), levels_(levels) {}
    uint16_t initial_levels() override { return levels_; }
    void set(int channel, bool on, CommandWindow window) override {
        auto command = protocol::modbus_write(channel, on);
        if (serial_->query(command, window.deadline) != command)
            throw std::runtime_error("Invalid Modbus relay acknowledgement");
    }
};

class LcusRelayBoard final : public IRelayBoard {
    std::unique_ptr<Serial> serial_;
    int channels_;
    uint16_t levels_;
public:
    LcusRelayBoard(std::unique_ptr<Serial> serial, int count, uint16_t levels)
        : serial_(std::move(serial)), channels_(count), levels_(levels) {}
    uint16_t initial_levels() override { return levels_; }
    void set(int channel, bool on, CommandWindow) override {
        check_channel(channel, channels_);
        auto frame = protocol::lcus_frame(channel, on);
        serial_->send({reinterpret_cast<const char*>(frame.data()), frame.size()});
    }
};

struct Ch340RelayProbe {
    bool modbus = false;
    int channels = 0;
    uint16_t levels{};
    explicit Ch340RelayProbe(Serial& port) {
        // Query 16 coils, never write coils to identify a serial adapter.
        if (auto coils = protocol::modbus_status(port.query(modbus_frame({0xfe, 1, 0, 0, 0, 16})))) {
            modbus = true;
            channels = 16;
            levels = *coils;
        } else channels = protocol::lcus_channels(port.query("\xff"), levels);
    }
};

class GpioRelayBoard final : public IRelayBoard {
    Fd lines_{-1};
    int channels_;
public:
    GpioRelayBoard(int chip, const json& board) : channels_(board.at("channel_count")) {
        const auto& lines = board.at("lines");
        if (!lines.is_array() || channels_ < 1 || channels_ > 16 || int(lines.size()) != channels_)
            throw std::invalid_argument("Expected 1-16 GPIO lines");
        gpio_v2_line_request request{};
        std::set<unsigned> used;
        for (const auto& line : lines) {
            if (!line.is_number_integer() || line < 0 || line > 27 || !used.insert(line.get<unsigned>()).second)
                throw std::invalid_argument("Expected distinct BCM lines 0-27");
            request.offsets[request.num_lines++] = line.get<unsigned>();
        }
        std::copy_n("local-audio", sizeof("local-audio"), request.consumer);
        request.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
        if (board.value("active_low", false)) request.config.flags |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;
        // Values are logical: zero requests inactive for both polarities, atomically.
        request.config.num_attrs = 1;
        request.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        request.config.attrs[0].attr.values = 0;
        request.config.attrs[0].mask = (1ULL << channels_) - 1;
        if (ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request))
            throw std::runtime_error("Cannot request GPIO relay lines");
        lines_.fd = request.fd;
    }

    uint16_t initial_levels() override {
        gpio_v2_line_values values{};
        values.mask = (1ULL << channels_) - 1;
        if (ioctl(lines_.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &values))
            throw std::runtime_error("Cannot read GPIO relay");
        return values.bits;
    }

    void set(int channel, bool on, CommandWindow) override {
        check_channel(channel, channels_);
        gpio_v2_line_values values{};
        values.mask = 1ULL << (channel - 1);
        values.bits = on ? values.mask : 0;
        if (ioctl(lines_.fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &values))
            throw std::runtime_error("Cannot write GPIO relay");
    }
};

std::string attribute(const fs::path& path) {
    std::ifstream file(path);
    std::string value;
    std::getline(file, value);
    return value;
}

fs::path usb_parent(const fs::path& path, std::string_view vendor, std::string_view product) {
    std::error_code ec;
    auto current = fs::canonical(path / "device", ec);
    while (!ec && current != current.root_path()) {
        auto vid = attribute(current / "idVendor");
        if (!vid.empty()) {
            if (vid == vendor && attribute(current / "idProduct") == product) return current;
            break;
        }
        current = current.parent_path();
    }
    return {};
}

std::string serial_hash(const fs::path& node) {
    auto path = usb_parent("/sys/class/tty" / node.filename(), "1a86", "7523");
    return path.empty() ? "" : port_hash(path.string());
}

struct Scan {
    json found = json::array();
    std::string type, id;
    int channels = 0;

    bool match(std::string_view kind, const std::string& identity, int count,
               std::string_view name, bool port_based = true) {
        if (!id.empty()) return type == kind && id == identity;
        found.push_back({{"id", identity}, {"type", kind}, {"channel_count", count},
                         {"name", name}, {"is_port_based", port_based}});
        return false;
    }

    std::unique_ptr<IRelayBoard> ftdi() {
        Ftdi ctx(ftdi_new(), ftdi_free);
        if (!ctx) throw FtdiError("Cannot initialize FTDI/libusb; check USB and netlink permissions");
        ftdi_device_list* list = nullptr;
        int found_count = ftdi_usb_find_all(ctx.get(), &list, 0x0403, 0x6001);
        std::unique_ptr<ftdi_device_list, decltype(&ftdi_list_free2)> devices(list, ftdi_list_free2);
        if (found_count < 0) throw FtdiError("Cannot enumerate FTDI USB devices");
        if (!found_count) return {};
        libusb_device* selected = nullptr;
        for (auto* item = list; item; item = item->next) {
            // Reading sysfs descriptors avoids claiming/resetting adapters during discovery.
            uint8_t ports[8];
            int depth = libusb_get_port_numbers(item->dev, ports, sizeof ports);
            if (depth <= 0) continue;
            std::string port = std::to_string(libusb_get_bus_number(item->dev));
            for (int i = 0; i < depth; ++i) port += (i ? "." : "-") + std::to_string(ports[i]);
            auto path = fs::path("/sys/bus/usb/devices") / port;
            auto serial = attribute(path / "serial");
            std::string identity = serial.empty() ? "FTDI:" + port_hash(port) : "FTDISN:";
            for (unsigned char ch : serial) identity += hex_byte(ch);
            auto product = attribute(path / "product");
            bool ro4 = product.find("Ro4") != product.npos || product.find("RO4") != product.npos;
            if (match("ftdi", identity, ro4 ? 4 : 8, ro4 ? "FTDI Ro4" : "FTDI relay", serial.empty())) {
                if (selected) throw std::runtime_error("Ambiguous FTDI relay identity");
                selected = item->dev;
            }
        }
        if (selected) return std::make_unique<FtdiRelayBoard>(std::move(ctx), selected, channels);
        return {};
    }

    std::unique_ptr<IRelayBoard> hid(const fs::path& node) {
        auto path = usb_parent("/sys/class/hidraw" / node.filename(), "16c0", "05df");
        if (path.empty()) return {};
        auto product = attribute(path / "product");
        if (!product.starts_with("USBRelay") || product.size() != 9 ||
            product.back() < '1' || product.back() > '8') return {};
        int count = product.back() - '0';
        if (match("hid", "HID:" + port_hash(path.string()), count, product) && channels == count)
            return std::make_unique<HidRelayBoard>(node.c_str(), count);
        return {};
    }

    std::unique_ptr<IRelayBoard> serial(const fs::path& node) {
        auto hash = serial_hash(node);
        if (hash.empty()) return {};
        if (id.empty()) {
            match("ch340", "CH340:" + hash, 0, "CH340 " + node.string());
            return {};
        }
        if (id != (type == "modbus" ? "MODBUS:" : "LCUS:") + hash) return {};
        auto port = std::make_unique<Serial>(node);
        Ch340RelayProbe probe(*port);
        if (probe.modbus && type == "modbus" && channels == 16)
            return std::make_unique<ModbusRelayBoard>(std::move(port), probe.levels);
        if (!probe.modbus && type == "lcus" && channels == probe.channels)
            return std::make_unique<LcusRelayBoard>(std::move(port), channels, probe.levels);
        return {};
    }

    std::unique_ptr<IRelayBoard> run(const json* board = nullptr) {
        if (board) {
            id = board->at("id");
            type = board->at("type");
            channels = board->at("channel_count");
            if (id.empty() || type.empty()) throw std::invalid_argument("Missing relay identity");
        }
        if (!board || type == "ftdi") {
            auto relay = ftdi();
            if (board) return relay;
        }
        std::set<std::string> labels;
        std::error_code ec;
        for (fs::directory_iterator it("/dev", ec), end; !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            auto name = path.filename().string();
            if ((!board || type == "hid") && name.starts_with("hidraw")) {
                if (auto relay = hid(path)) return relay;
            } else if ((!board || type == "lcus" || type == "modbus") && name.starts_with("ttyUSB")) {
                if (auto relay = serial(path)) return relay;
            } else if ((!board || type == "gpio") && name.starts_with("gpiochip")) {
                Fd chip(open(path.c_str(), O_RDONLY | O_CLOEXEC));
                gpiochip_info info{};
                if (chip.fd < 0 || ioctl(chip.fd, GPIO_GET_CHIPINFO_IOCTL, &info)) continue;
                std::string label(info.label);
                if (label != "pinctrl-rp1" && label != "pinctrl-bcm2711" &&
                    label != "pinctrl-bcm2835") continue;
                if (!labels.insert(label).second) continue;
                if (match("gpio", "GPIO:" + port_hash(label), 16, "Pi GPIO " + label, false))
                    return std::make_unique<GpioRelayBoard>(chip.fd, *board);
            }
        }
        return {};
    }
};
}

json discover_hardware() {
    Scan scan;
    scan.run();
    return std::move(scan.found);
}

json identify_serial(const std::string& id, bool mock) {
    if (mock) {
        if (id == "CH340:00000002")
            return {{"id", "LCUS:00000002"}, {"type", "lcus"}, {"channel_count", 4}};
        return nullptr;
    }
    for (const auto& entry : fs::directory_iterator("/dev")) {
        if (!entry.path().filename().string().starts_with("ttyUSB")) continue;
        auto hash = serial_hash(entry.path());
        if (hash.empty() || id != "CH340:" + hash) continue;
        Serial port(entry.path());
        Ch340RelayProbe probe(port);
        if (!probe.channels) break;
        return {{"id", (probe.modbus ? "MODBUS:" : "LCUS:") + hash},
                {"type", probe.modbus ? "modbus" : "lcus"}, {"channel_count", probe.channels}};
    }
    return nullptr;
}

std::unique_ptr<IRelayBoard> open_hardware(const json& board) {
    auto relay = Scan{}.run(&board);
    if (!relay) throw std::runtime_error("Relay board not found or channel count changed");
    return relay;
}
}
