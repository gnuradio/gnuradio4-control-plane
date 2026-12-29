#include "gr4cp/api/wasm_api.hpp"

#include "../catalog/block_catalog_json.hpp"
#include "session_json.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace gr4cp::api {

namespace {

using Json = nlohmann::json;

Json scheduler_to_json(const domain::SchedulerDescriptor& scheduler) {
    return Json{{"id", scheduler.id}};
}

Json schedulers_to_json(const std::vector<domain::SchedulerDescriptor>& schedulers) {
    auto body = Json::array();
    for (const auto& scheduler : schedulers) {
        body.push_back(scheduler_to_json(scheduler));
    }
    return body;
}

Json block_settings_update_to_json(const app::BlockSettingsUpdateResult& result) {
    return Json{
        {"session_id", result.session_id},
        {"block", result.block},
        {"applied_via", result.applied_via},
        {"accepted", result.accepted},
    };
}

WasmResponse json_response(const Json& body, const int status = 200) {
    return WasmResponse{status, "application/json", body.dump()};
}

WasmResponse error_response(const int status, const std::string& code, const std::string& message) {
    return json_response(Json{{"error", {{"code", code}, {"message", message}}}}, status);
}

WasmResponse no_content_response() {
    return WasmResponse{204, "", ""};
}

// Decodes percent escapes. Throws ValidationError for a malformed escape.
std::string decode_percent_encoded(std::string_view value) {
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        const char ch = value[index];
        const auto hex = value.substr(index + 1, 2);
        if (ch == '%' && hex.size() == 2 && hex.find('/') == std::string_view::npos) {
            unsigned byte = 0;
            if (std::from_chars(hex.data(), hex.data() + 2, byte, 16).ptr != hex.data() + 2) {
                throw app::ValidationError("the request holds a malformed percent escape");
            }
            decoded.push_back(static_cast<char>(byte));
            index += 2;
        } else {
            decoded.push_back(ch);
        }
    }
    return decoded;
}

// Decodes a key or a value of a query, where a `+` stands for a space.
std::string decode_query_part(std::string_view value) {
    std::string part(value);
    std::ranges::replace(part, '+', ' ');
    return decode_percent_encoded(part);
}

// Query parameters of the dispatched request target, already percent-decoded.
class QueryParams {
public:
    explicit QueryParams(std::string_view query) {
        std::size_t start = 0;
        while (start <= query.size() && !query.empty()) {
            const auto end = query.find('&', start);
            const auto token = query.substr(start, end == std::string_view::npos ? query.size() - start : end - start);
            if (!token.empty()) {
                const auto separator = token.find('=');
                if (separator == std::string_view::npos) {
                    params_.emplace_back(decode_query_part(token), std::string{});
                } else {
                    params_.emplace_back(decode_query_part(token.substr(0, separator)),
                                         decode_query_part(token.substr(separator + 1)));
                }
            }
            if (end == std::string_view::npos) {
                break;
            }
            start = end + 1;
        }
    }

    std::string value(std::string_view name) const {
        for (const auto& [key, value] : params_) {
            if (key == name) {
                return value;
            }
        }
        return {};
    }

private:
    std::vector<std::pair<std::string, std::string>> params_;
};

Json parse_json_body(const std::string& body) {
    try {
        return Json::parse(body);
    } catch (const Json::parse_error&) {
        throw app::ValidationError("request body must be valid JSON");
    }
}

runtime::BlockSettingsMode parse_settings_mode(const QueryParams& params) {
    const auto mode = params.value("mode");
    if (mode.empty() || mode == "staged") {
        return runtime::BlockSettingsMode::Staged;
    }
    if (mode == "immediate") {
        return runtime::BlockSettingsMode::Immediate;
    }
    throw app::ValidationError("mode must be 'staged' or 'immediate'");
}

std::string get_required_grc(const Json& body) {
    const auto it = body.find("grc");
    if (it == body.end() || !it->is_string() || it->get_ref<const std::string&>().empty()) {
        throw app::ValidationError("grc must be a non-empty string");
    }
    return it->get<std::string>();
}

std::string get_optional_name(const Json& body) {
    const auto it = body.find("name");
    if (it == body.end() || it->is_null()) {
        return "";
    }
    if (!it->is_string()) {
        throw app::ValidationError("name must be a string");
    }
    return it->get<std::string>();
}

std::optional<std::string> get_optional_scheduler_id(const Json& body) {
    const auto it = body.find("scheduler_id");
    if (it == body.end() || it->is_null()) {
        return std::nullopt;
    }
    if (!it->is_string()) {
        throw app::ValidationError("scheduler_id must be a string");
    }
    auto scheduler_id = it->get<std::string>();
    if (scheduler_id.empty()) {
        return std::nullopt;
    }
    return scheduler_id;
}

WasmResponse current_error_response() {
    try {
        throw;
    } catch (const app::ValidationError& error) {
        return error_response(400, "validation_error", error.what());
    } catch (const app::BlockNameAmbiguousError& error) {
        return error_response(400, "block_name_ambiguous", error.what());
    } catch (const app::NotFoundError& error) {
        return error_response(404, error.code(), error.what());
    } catch (const app::InvalidStateError& error) {
        return error_response(409, "invalid_state", error.what());
    } catch (const app::StartSettingsError& error) {
        return error_response(409, "settings_refused", error.what());
    } catch (const app::GraphRefusedError& error) {
        return error_response(409, "graph_refused", error.what());
    } catch (const app::RuntimeError& error) {
        return error_response(500, "runtime_error", error.what());
    } catch (const catalog::SchedulerCatalogLoadError& error) {
        return error_response(500, "scheduler_catalog_error", error.what());
    } catch (const catalog::CatalogLoadError& error) {
        return error_response(500, "catalog_error", error.what());
    } catch (const std::exception&) {
        return error_response(500, "internal_error", "internal server error");
    } catch (...) {
        return error_response(500, "internal_error", "internal server error");
    }
}

// Route patterns mirror the cpp-httplib table in http_server.cpp; keep the two in sync when
// adding or changing endpoints. Order matters: the more specific /sessions/... routes have to
// be tried before the bare /sessions/(id) ones.
const std::regex& block_id_route() {
    static const std::regex pattern{R"(/blocks/(.+))"};
    return pattern;
}

const std::regex& scheduler_id_route() {
    static const std::regex pattern{R"(/schedulers/(.+))"};
    return pattern;
}

const std::regex& session_http_stream_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/streams/(.+)/http)"};
    return pattern;
}

const std::regex& session_ws_stream_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/streams/(.+)/ws)"};
    return pattern;
}

const std::regex& session_settings_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/blocks/(.+)/settings)"};
    return pattern;
}

const std::regex& session_start_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/start)"};
    return pattern;
}

const std::regex& session_stop_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/stop)"};
    return pattern;
}

const std::regex& session_restart_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+)/restart)"};
    return pattern;
}

const std::regex& session_id_route() {
    static const std::regex pattern{R"(/sessions/([A-Za-z0-9_]+))"};
    return pattern;
}

}  // namespace

WasmApi::WasmApi(app::SessionService& session_service,
                 app::SessionStreamService& session_stream_service,
                 app::BlockCatalogService& block_catalog_service,
                 app::SchedulerCatalogService& scheduler_catalog_service,
                 app::BlockSettingsService& block_settings_service)
    : session_service_(session_service),
      session_stream_service_(session_stream_service),
      block_catalog_service_(block_catalog_service),
      scheduler_catalog_service_(scheduler_catalog_service),
      block_settings_service_(block_settings_service) {}

WasmResponse WasmApi::dispatch(const std::string& method, const std::string& target, const std::string& body) const {
    (void)session_stream_service_;

    const auto query_start = target.find('?');
    const auto path = query_start == std::string::npos ? target : target.substr(0, query_start);

    try {
        // Refuses a malformed escape on every path, as the HTTP server does. The session routes match no percent sign, so a
        // check after the match would miss it.
        (void)decode_percent_encoded(path);
        const QueryParams params(query_start == std::string::npos ? std::string_view{}
                                                                  : std::string_view(target).substr(query_start + 1));
        std::smatch matches;

        if (method == "GET") {
            if (path == "/healthz") {
                return json_response(Json{{"ok", true}, {"server_instance_id", server_instance_id()}});
            }
            if (path == "/blocks") {
                return json_response(catalog::blocks_to_json(block_catalog_service_.list()));
            }
            if (std::regex_match(path, matches, block_id_route())) {
                return json_response(catalog::block_to_json(block_catalog_service_.get(decode_percent_encoded(matches[1].str()))));
            }
            if (path == "/schedulers") {
                return json_response(schedulers_to_json(scheduler_catalog_service_.list()));
            }
            if (std::regex_match(path, matches, scheduler_id_route())) {
                return json_response(
                    scheduler_to_json(scheduler_catalog_service_.get(decode_percent_encoded(matches[1].str()))));
            }
            if (path == "/sessions") {
                return json_response(sessions_to_json(session_service_));
            }
            if (std::regex_match(path, matches, session_http_stream_route())) {
                const auto stream_response =
                    session_service_.fetch_http_stream(matches[1].str(), decode_percent_encoded(matches[2].str()));
                return WasmResponse{stream_response.status, stream_response.content_type, stream_response.body};
            }
            if (std::regex_match(path, matches, session_ws_stream_route())) {
                const auto route = session_service_.resolve_websocket_stream(matches[1].str(),
                                                                             decode_percent_encoded(matches[2].str()));
                return json_response(Json{
                    {"transport", "wasm_in_process"},
                    {"host", route.internal.host},
                    {"port", route.internal.port},
                    {"path", route.internal.path},
                    {"endpoint", route.internal.endpoint},
                });
            }
            if (std::regex_match(path, matches, session_settings_route())) {
                return json_response(Json{{"settings",
                                           block_settings_service_.get(matches[1].str(),
                                                                       decode_percent_encoded(matches[2].str()))}});
            }
            if (std::regex_match(path, matches, session_id_route())) {
                const auto session = session_service_.get(matches[1].str());
                return json_response(session_to_json(session, session_service_.active_stream_plan(session.id)));
            }
        } else if (method == "POST") {
            if (path == "/sessions") {
                const auto request_body = parse_json_body(body);
                const auto session = session_service_.create(get_optional_name(request_body),
                                                             get_required_grc(request_body),
                                                             get_optional_scheduler_id(request_body));
                return json_response(session_to_json(session), 201);
            }
            if (std::regex_match(path, matches, session_start_route())) {
                return json_response(session_to_json(session_service_.start(matches[1].str())));
            }
            if (std::regex_match(path, matches, session_stop_route())) {
                return json_response(session_to_json(session_service_.stop(matches[1].str())));
            }
            if (std::regex_match(path, matches, session_restart_route())) {
                return json_response(session_to_json(session_service_.restart(matches[1].str())));
            }
            if (std::regex_match(path, matches, session_settings_route())) {
                const auto result = block_settings_service_.update(matches[1].str(),
                                                                   decode_percent_encoded(matches[2].str()),
                                                                   parse_json_body(body),
                                                                   parse_settings_mode(params));
                return json_response(block_settings_update_to_json(result));
            }
        } else if (method == "DELETE") {
            if (std::regex_match(path, matches, session_id_route())) {
                session_service_.remove(matches[1].str());
                return no_content_response();
            }
        }
    } catch (...) {
        return current_error_response();
    }

    return error_response(404, "not_found", "no route matches " + method + " " + path);
}

}  // namespace gr4cp::api
