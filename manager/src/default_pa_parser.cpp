#include "default_pa_parser.h"
#include "atomic_yaml.h"
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace manager {
namespace {
Names split(const std::string& value) {
    Names parts;
    std::istringstream input(value);
    for (std::string part; std::getline(input, part, ',');) parts.push_back(part);
    if (value.ends_with(',')) parts.emplace_back();
    return parts;
}

// Strip one layer of quoting at a time: sink_properties is itself a property list.
Properties parse_args(std::string_view args) {
    Properties result;
    std::string token;
    char quote = 0;
    for (size_t i = 0; i <= args.size(); ++i) {
        char c = i == args.size() ? ' ' : args[i];
        if (c == '\\' && i + 1 < args.size()) token += args[++i];
        else if (quote && c == quote) quote = 0;
        else if (!quote && (c == '\'' || c == '"')) quote = c;
        else if (!quote && (c == ' ' || c == '\t' || c == '\r')) {
            if (token.empty()) continue;
            auto eq = token.find('=');
            if (!eq || eq == token.npos || !result.emplace(token.substr(0, eq), token.substr(eq + 1)).second)
                throw std::invalid_argument("Invalid module argument");
            token.clear();
        } else if (!quote && token.empty() && c == '#') break;
        else token += c;
    }
    if (quote) throw std::invalid_argument("Unclosed quote");
    return result;
}

std::string contents(const std::filesystem::path& path) {
    struct stat info{};
    if (stat(path.c_str(), &info)) throw DefaultPaReadError(errno, std::generic_category());
    if (!S_ISREG(info.st_mode) || !(info.st_mode & 0444))
        throw DefaultPaReadError(std::make_error_code(std::errc::permission_denied));
    std::ifstream input(path);
    if (!input) throw DefaultPaReadError(errno, std::generic_category());
    try {
        return {std::istreambuf_iterator<char>(input), {}};
    } catch (const std::ios_base::failure& error) {
        throw DefaultPaReadError(error.code());
    }
}
}

std::optional<CustomSink> parse_module(const std::string& module, std::string_view args,
                                      std::string* unsupported) try {
    if (module != "module-remap-sink" && module != "module-combine-sink") return {};
    auto fields = parse_args(args);
    CustomSink sink;
    sink.name = fields["sink_name"];
    auto properties = parse_args(fields["sink_properties"]);
    sink.description = properties["device.description"];
    if (module == "module-remap-sink") {
        sink.master = fields["master"];
        sink.master_channels = split(fields["master_channel_map"]);
        if (fields.contains("remix")) {
            auto value = fields["remix"];
            sink.remix_explicit = true;
            sink.remix = value == "yes" || value == "true" || value == "1";
            if (!sink.remix && value != "no" && value != "false" && value != "0") return {};
        }
    } else sink.slaves = split(fields["slaves"]);
    sink.validate();
    if (fields.contains("channels") && fields["channels"] != std::to_string(sink.channels().size())) return {};
    if (fields.contains("channel_map") && split(fields["channel_map"]) != sink.channels()) return {};
    // Flag options we cannot reproduce rather than silently dropping them.
    for (auto key : {"sink_name", "sink_properties", "channels", "channel_map"}) fields.erase(key);
    if (sink.remap()) {
        for (auto key : {"master", "master_channel_map", "remix"}) fields.erase(key);
    } else fields.erase("slaves");
    properties.erase("device.description");
    if (!fields.empty() || !properties.empty()) {
        if (!unsupported) return {};
        *unsupported = !fields.empty() ? fields.begin()->first : "sink_properties." + properties.begin()->first;
    }
    return sink;
} catch (const std::invalid_argument&) {
    return {};
}

DefaultPa::DefaultPa(const std::filesystem::path& path) : path_(path), text_(contents(path)) {
    std::istringstream file(text_);
    std::string logical;
    size_t first = 0, number = 0;
    for (std::string line; std::getline(file, line);) {
        ++number;
        if (line.ends_with('\r')) line.pop_back();
        if (line.ends_with('\\')) {
            line.pop_back();
            logical += line;
            continue;
        }
        std::istringstream command(logical + line);
        logical.clear();
        std::string verb, module, args;
        command >> verb >> module;
        std::getline(command, args);
        if (verb == "load-module") {
            std::string option;
            if (auto sink = parse_module(module, args, &option); sink && sinks.emplace(sink->name, *sink).second) {
                if (!option.empty()) unsupported[sink->name] = option;
                for (auto i = first; i < number; ++i) lines_[i] = sink->name;
            } else {
                // These lines stay active even when their channel layout or module is unsupported.
                try {
                    auto fields = parse_args(args);
                    auto name = fields.contains("sink_name") ? fields.at("sink_name") : module;
                    for (auto key : {"master", "slaves", "sink", "sink_master"})
                        if (fields.contains(key))
                            for (const auto& dep : split(fields.at(key))) retained_references_[dep] = name;
                } catch (const std::invalid_argument&) {
                    // Not a PulseAudio key=value argument list.
                }
            }
        } else if (verb == "set-default-sink" || verb == "set-sink-volume" || verb == "set-sink-mute" ||
                   verb == "set-sink-port" || verb == "suspend-sink" || verb == "update-sink-proplist") {
            retained_references_[module] = verb;
        }
        first = number;
    }
}

std::string DefaultPa::import_conflict(const std::set<std::string>& selected) const {
    for (const auto& dep : selected)
        if (auto it = retained_references_.find(dep); it != retained_references_.end())
            return it->second + " still references " + dep + " in default.pa";
    for (const auto& [name, def] : sinks) {
        if (selected.contains(name)) continue;
        for (const auto& dep : def.dependencies())
            if (selected.contains(dep))
                return name + " depends on " + dep + "; import both together";
    }
    return {};
}

bool DefaultPa::comment(const std::set<std::string>& selected) const try {
    struct stat info{};
    if (selected.empty() || lstat(path_.c_str(), &info) || !S_ISREG(info.st_mode)
        || !(info.st_mode & 0222) || contents(path_) != text_) return false;
    auto backup = path_.string() + ".mra-backup";
    if (!std::filesystem::exists(backup)) std::filesystem::copy_file(path_, backup);
    std::string updated;
    size_t number = 0, start = 0;
    while (start < text_.size()) {
        auto it = lines_.find(number++);
        if (it != lines_.end() && selected.contains(it->second)) updated += "# [MRA-IMPORTED] ";
        auto end = text_.find('\n', start);
        if (end == text_.npos) end = text_.size();
        else ++end;
        updated.append(text_, start, end - start);
        start = end;
    }
    AtomicYaml::write_text(path_, updated, info.st_mode & 0777);
    return true;
} catch (const std::system_error&) {
    return false;
}
}
