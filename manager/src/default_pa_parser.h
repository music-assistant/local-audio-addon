#pragma once
#include "custom_sinks.h"

namespace manager {
struct DefaultPaReadError : std::system_error {
    using std::system_error::system_error;
};

std::optional<CustomSink> parse_module(const std::string& module, std::string_view args,
                                       std::string* unsupported = nullptr);

class DefaultPa {
    std::filesystem::path path_;
    std::string text_;
    std::map<size_t, std::string> lines_;
    std::map<std::string, std::string> retained_references_;
public:
    Definitions sinks;
    Properties unsupported;
    explicit DefaultPa(const std::filesystem::path& path);
    std::string import_conflict(const std::set<std::string>& selected) const;
    bool comment(const std::set<std::string>& selected) const;
};
}
