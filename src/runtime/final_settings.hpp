#pragma once

#include <expected>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "gr4cp/runtime/block_settings.hpp"

#include <gnuradio-4.0/SettingValue.hpp>

namespace gr4cp::runtime::detail {

// Returns each key of a settings result that failed, with its reason. A pending key and a key that holds a value are no
// failure.
inline gr::settings::Rejected failed_keys(const gr::settings::Values& values) {
    gr::settings::Rejected failed;
    for (const auto& [key, entry] : values) {
        if (entry.isFailed()) {
            failed.push_back(gr::settings::Rejection{.key = key, .reason = entry.reason});
        }
    }
    return failed;
}

// An ended block's values and lookup identity, without a handle keeping the block alive.
struct CapturedBlock {
    std::string unique_name;
    std::string block_name;
    std::string type_name;
    gr::property_map settings;
    std::optional<std::string> capture_error;

    std::string_view uniqueName() const { return unique_name; }
    std::string_view name() const { return block_name; }
    std::string_view typeName() const { return type_name; }
    std::expected<gr::settings::Value, gr::settings::Rejected> get(const std::string& key) const {
        const auto it = settings.find(key);
        if (it == settings.end()) {
            return std::unexpected(gr::settings::Rejected{{.key = key, .reason = "the ended run holds no value"}});
        }
        return gr::settings::Value{.value = it->second};
    }
    gr::property_map get() const {
        if (capture_error.has_value()) {
            throw std::runtime_error(*capture_error);
        }
        return settings;
    }
};

// Called only after the runtime has joined its workers and stop hooks. Capture failures remain explicit read
// errors for their blocks; other blocks still retain all their values.
template <typename Block>
auto capture_settings(const std::map<std::string, Block, std::less<>>& blocks) {
    std::map<std::string, CapturedBlock, std::less<>> captured;
    for (const auto& [unique_name, block] : blocks) {
        CapturedBlock snapshot{unique_name, std::string(block.name()), std::string(block.typeName()), {}, {}};
        try {
            snapshot.settings = gr::settings::heldValues(block.get());
        } catch (const std::exception& error) {
            snapshot.capture_error = std::format("final settings capture failed for block {}: {}", unique_name, error.what());
        }
        captured.emplace(unique_name, std::move(snapshot));
    }
    return captured;
}

}  // namespace gr4cp::runtime::detail
