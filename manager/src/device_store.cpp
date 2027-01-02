#include "device_store.h"
#include "atomic_yaml.h"
#include <algorithm>
#include <cctype>

namespace manager {
std::string property(const Properties& props, const std::string& name) {
    auto it = props.find(name);
    return it == props.end() ? "" : it->second;
}

static std::string key_part(std::string value) {
    for (char& c : value)
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '.' && c != ':')
            c = '_';
    return value;
}

Identity identify(const Properties& props, const std::string& fallback) {
    Identity id;
    auto get = [&](const char* name) { return property(props, name); };
    auto path = get("device.bus_path"), serial = get("device.serial");
    auto vendor = get("device.vendor.id"), product = get("device.product.id");
    auto long_name = get("alsa.long_card_name");
    if (!path.empty()) {
        id.key = "path_" + key_part(path);
        if (!serial.empty()) id.legacy = "serial_" + key_part(serial);
    } else if (!serial.empty()) id.key = "serial_" + key_part(serial);
    else if (!vendor.empty() && !product.empty()) {
        id.key = "vidpid_" + key_part(vendor + ":" + product);
        if (!long_name.empty()) id.key += "_" + key_part(long_name);
    } else id.key = "sink_" + key_part(fallback);

    for (auto name : {"device.bus_path", "device.serial", "device.vendor.id",
                      "device.product.id", "alsa.long_card_name", "device.hid", "alsa.card"})
        if (auto value = get(name); !value.empty()) id.identifiers[name] = value;
    auto bus = get("device.bus");
    if (bus == "bluetooth" || fallback.starts_with("bluez") || !get("api.bluez5.address").empty()) {
        id.bus_type = "bluetooth";
        auto mac = get("api.bluez5.address");
        if (mac.empty()) mac = get("device.string");
        if (mac.empty() && fallback.starts_with("bluez") && fallback.find('.') != fallback.npos)
            mac = fallback.substr(fallback.find('.') + 1, 17);
        std::replace(mac.begin(), mac.end(), '_', ':');
        if (mac.size() == 17 && mac.find_first_not_of("0123456789abcdefABCDEF:") == mac.npos)
            id.identifiers["mac"] = mac;
        auto codec = get("api.bluez5.codec");
        if (codec.empty()) codec = get("bluetooth.codec");
        if (!codec.empty()) id.identifiers["codec"] = codec;
    } else if (fallback.find("hdmi") != fallback.npos || get("device.profile.name").starts_with("hdmi"))
        id.bus_type = "hdmi";
    else if (bus == "usb" || path.find("usb") != path.npos) id.bus_type = "usb";
    else if (bus == "pci" || path.starts_with("pci")) id.bus_type = "pci";
    else id.bus_type = "virtual";
    return id;
}

Identity sink_id(const AudioSnapshot& audio, const Sink& sink) {
    auto card = std::ranges::find(audio.cards, sink.card, &Card::index);
    auto props = sink.properties;
    if (card != audio.cards.end()) props.insert(card->properties.begin(), card->properties.end());
    auto id = identify(props, sink.name);
    if (card != audio.cards.end() && std::ranges::count(audio.sinks, sink.card, &Sink::card) > 1) {
        id.base_key = id.key;
        id.key += "_" + identify({}, sink.name).key;
    }
    return id;
}

std::map<uint32_t, std::string> card_labels(const std::vector<Card>& cards) {
    std::map<uint32_t, std::string> labels;
    std::map<std::string, unsigned> counts;
    for (const auto& card : cards) {
        auto& label = labels[card.index];
        label = property(card.properties, "device.description");
        if (label.empty()) label = card.name;
        ++counts[label];
    }
    for (auto& [index, label] : labels)
        if (counts[label] > 1) label += " (card " + std::to_string(index) + ")";
    return labels;
}

static YAML::Node load(const std::filesystem::path& file) {
    if (!std::filesystem::exists(file)) return YAML::Node(YAML::NodeType::Map);
    auto root = YAML::LoadFile(file.string());
    if (!root.IsMap()) throw std::runtime_error("Invalid audio settings");
    return root;
}

static YAML::Node lookup(const YAML::Node& root, const Identity& id) {
    if (root[id.key]) return root[id.key];
    if (!id.base_key.empty() && root[id.base_key]) return root[id.base_key];
    if (!id.legacy.empty() && root[id.legacy]) return root[id.legacy];
    return YAML::Node(YAML::NodeType::Map);
}

DeviceSettings DeviceStore::device(const Identity& id) const {
    auto root = load(devices_);
    auto node = lookup(root, id);
    DeviceSettings result{node["alias"].as<std::string>(""), node["last_known_sink"].as<std::string>(""),
            node["hidden"].as<bool>(false), std::clamp(node["max_volume"].as<int>(100), 0, 100)};
    // HID opt-in is not inherited from a sibling sink or a replacement at the same port.
    if (id.bus_type == "usb" && root[id.key] && node["hid_buttons"]) {
        auto saved = node["identifiers"];
        for (auto key : {"device.serial", "device.vendor.id", "device.product.id"})
            if (saved && saved[key] && saved[key].as<std::string>() != property(id.identifiers, key))
                return result;
        auto hid = node["hid_buttons"];
        result.hid_buttons.enabled = hid["enabled"].as<bool>(false);
        result.hid_buttons.last_input_path = hid["last_input_path"].as<std::string>("");
    }
    return result;
}

CardSettings DeviceStore::card(const Identity& id) const {
    auto node = lookup(load(profiles_), id);
    return {node["card_name"].as<std::string>(""), node["profile_name"].as<std::string>(""),
            node["boot_muted"].as<std::string>("unset"),
            std::clamp(node["max_volume"].as<int>(100), 0, 100)};
}

// Migrate on the next authorized write, never as a side effect of discovery.
static void save(const std::filesystem::path& file, const Identity& id, const YAML::Node& node) {
    auto root = load(file);
    if (id.base_key.empty() && !id.legacy.empty() && !root[id.key]) root.remove(id.legacy);
    root[id.key] = node;
    AtomicYaml::write(file, root);
}

void DeviceStore::save_device(const Identity& id, const DeviceSettings& settings) {
    YAML::Node node;
    node["alias"] = settings.alias;
    node["hidden"] = settings.hidden;
    node["max_volume"] = std::clamp(settings.max_volume, 0, 100);
    node["last_known_sink"] = settings.last_known_sink;
    node["identifiers"] = id.identifiers;
    if (id.bus_type == "usb") {
        node["hid_buttons"]["enabled"] = settings.hid_buttons.enabled;
        node["hid_buttons"]["last_input_path"] = settings.hid_buttons.last_input_path;
    }
    save(devices_, id, node);
}

void DeviceStore::save_card(const Identity& id, const CardSettings& settings) {
    YAML::Node node;
    node["card_name"] = settings.card_name;
    node["profile_name"] = settings.profile_name;
    node["boot_muted"] = settings.boot_muted;
    node["max_volume"] = std::clamp(settings.max_volume, 0, 100);
    save(profiles_, id, node);
}
}
