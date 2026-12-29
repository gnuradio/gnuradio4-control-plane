#include "gr4cp/app/block_settings_service.hpp"
#include "../runtime/settings_json.hpp"

#include <concepts>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>

#include "gr4cp/app/session_service.hpp"

namespace gr4cp::app {

BlockSettingsService::BlockSettingsService(SessionService& sessions, runtime::RuntimeManager& runtime_manager)
    : sessions_(sessions), runtime_manager_(runtime_manager) {}

BlockSettingsUpdateResult BlockSettingsService::update(const std::string& session_id,
                                                       const std::string& block_unique_name,
                                                       const Json& patch,
                                                       runtime::BlockSettingsMode mode) {
    const auto session = load_running_session_or_throw(session_id);
    const auto property_map = json_to_property_map(patch);

    try {
        runtime_manager_.set_block_settings(session, block_unique_name, property_map, mode);
    } catch (const runtime::BlockNotFoundError& error) {
        throw NotFoundError("block_not_found", error.what());
    } catch (const runtime::BlockNameAmbiguousError& error) {
        throw BlockNameAmbiguousError(error.what());
    } catch (const runtime::SessionNotRunningError& error) {
        throw InvalidStateError(error.what());
    } catch (const runtime::SettingsRefusedError& error) {
        throw ValidationError(error.what());
    } catch (const std::exception& error) {
        throw RuntimeError(error.what());
    }

    return BlockSettingsUpdateResult{
        .session_id = session.id,
        .block = block_unique_name,
        .applied_via = std::string(runtime::to_string(mode)),
        .accepted = true,
    };
}

BlockSettingsService::Json BlockSettingsService::get(const std::string& session_id,
                                                     const std::string& block_unique_name) {
    const auto session = sessions_.get(session_id);

    try {
        return runtime::property_map_to_json(runtime_manager_.get_block_settings(session, block_unique_name));
    } catch (const runtime::BlockNotFoundError& error) {
        throw NotFoundError("block_not_found", error.what());
    } catch (const runtime::BlockNameAmbiguousError& error) {
        throw BlockNameAmbiguousError(error.what());
    } catch (const runtime::SessionNotRunningError& error) {
        throw InvalidStateError(error.what());
    } catch (const std::exception& error) {
        throw RuntimeError(error.what());
    }
}

domain::Session BlockSettingsService::load_running_session_or_throw(const std::string& session_id) {
    auto session = sessions_.get(session_id);
    if (session.state != domain::SessionState::Running) {
        throw InvalidStateError("session not running: " + session_id);
    }
    return session;
}

gr::property_map BlockSettingsService::json_to_property_map(const Json& value) {
    if (!value.is_object()) {
        throw ValidationError("settings body must be a JSON object");
    }

    gr::property_map result;
    for (const auto& [key, item] : value.items()) {
        try {
            result.insert_or_assign(std::pmr::string(key), json_to_pmt_value(item));
        } catch (const ValidationError& error) {
            throw ValidationError(std::format("setting {}: {}", key, error.what()));
        }
    }
    return result;
}

gr::pmt::Value BlockSettingsService::json_to_pmt_value(const Json& value) {
    if (value.is_null()) {
        return gr::pmt::Value{};
    }
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    // is_number_integer() also holds for an unsigned number. This test comes before it.
    if (value.is_number_unsigned()) {
        constexpr auto lowest = std::numeric_limits<std::int64_t>::min();
        constexpr auto highest = std::numeric_limits<std::int64_t>::max();
        const auto raw = value.get<std::uint64_t>();
        if (raw > static_cast<std::uint64_t>(highest)) {
            throw ValidationError(
                std::format("integer {} is outside the signed 64-bit range {} to {}", raw, lowest, highest));
        }
        return static_cast<std::int64_t>(raw);
    }
    if (value.is_number_integer()) {
        return value.get<std::int64_t>();
    }
    if (value.is_number_float()) {
        return value.get<double>();
    }
    if (value.is_string()) {
        return value.get<std::string>();
    }
    if (value.is_object()) {
        return json_to_property_map(value);
    }
    if (value.is_array()) {
        // the block converts each element to its setting's element type, and refuses an element that does not convert
        gr::Tensor<gr::pmt::Value> elements;
        elements.reserve(value.size());
        for (const auto& element : value) {
            elements.push_back(json_to_pmt_value(element));
        }
        return elements;
    }
    throw ValidationError("unsupported JSON value in settings body");
}

}  // namespace gr4cp::app
