#include "gr4cp/api/http_server.hpp"
#include "gr4cp/api/wasm_api.hpp"

#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "gr4cp/runtime/stub_runtime_manager.hpp"
#include "gr4cp/storage/in_memory_session_repository.hpp"

namespace {

using Json = nlohmann::json;

class TestBlockCatalogProvider final : public gr4cp::catalog::BlockCatalogProvider {
public:
    std::vector<gr4cp::domain::BlockDescriptor> list() const override {
        gr4cp::domain::BlockPortDescriptor port("inputs", "float32");
        port.cardinality_kind = gr4cp::domain::BlockPortCardinalityKind::Dynamic;
        port.schema_version = 1;
        port.collection_kind = "dynamic";
        port.port_kind = "stream";
        port.is_optional = false;
        port.is_synchronous = false;
        port.count_source = "setting";
        port.size_parameter = "width";
        port.expected_port_count = 3;
        port.current_port_count = 0;
        port.max_port_count = 32;
        gr4cp::domain::BlockDescriptor block;
        block.id = "selector";
        block.inputs.push_back(port);
        auto& output = block.outputs.emplace_back("outputs", "uint32");
        output.schema_version = 1;
        output.collection_kind = "fixed";
        output.fixed_extent = 0;
        output.port_kind = "stream";
        output.is_optional = true;
        output.is_synchronous = true;
        auto& width = block.parameters.emplace_back("width", "int", false, 0, "Inputs");
        width.declared_type = "uint32";
        width.update_policy = "topology";
        width.unit = "ports";
        width.limits = "under 32";
        width.minimum = 0;
        width.minimum_excluded = false;
        width.maximum = 32;
        width.maximum_excluded = true;
        width.one_of = std::vector<gr4cp::domain::BlockParameterConstraint>{0, 2, 8};
        auto& device = block.parameters.emplace_back("device", "string", false, nullptr, "Device");
        device.runtime_default = true;
        return {block};
    }
};

class EmptySchedulerCatalogProvider final : public gr4cp::catalog::SchedulerCatalogProvider {
public:
    std::vector<gr4cp::domain::SchedulerDescriptor> list() const override { return {}; }
};

// A runtime whose every start stops on a setting.
class SettingRefusingRuntimeManager final : public gr4cp::runtime::RuntimeManager {
public:
    void prepare(const gr4cp::domain::Session&) override {}
    void start(const gr4cp::domain::Session&) override {
        throw gr4cp::runtime::StartSettingsError("source0.gain: out of range [0, 1]: 2");
    }
    std::optional<std::string> stop(const gr4cp::domain::Session&) override { return std::nullopt; }
    void destroy(const gr4cp::domain::Session&) override {}
    std::optional<gr4cp::domain::StreamRuntimePlan> active_stream_plan(const gr4cp::domain::Session&) override {
        return std::nullopt;
    }
    gr4cp::runtime::HttpStreamResponse fetch_http_stream(const gr4cp::domain::Session&, const std::string&) override {
        return {};
    }
    gr4cp::runtime::WebSocketStreamRoute resolve_websocket_stream(const gr4cp::domain::Session&,
                                                                  const std::string&) override {
        throw gr4cp::runtime::SessionNotRunningError("no run");
    }
    void set_block_settings(const gr4cp::domain::Session&,
                            const std::string&,
                            const gr::property_map&,
                            gr4cp::runtime::BlockSettingsMode) override {}
    gr::property_map get_block_settings(const gr4cp::domain::Session&, const std::string&) override { return {}; }
    gr4cp::runtime::RunObservation observe(const gr4cp::domain::Session&) override { return {}; }
};

class WasmApiTest : public ::testing::Test {
protected:
    void TearDown() override {
        http_server.stop();
        if (http_thread.joinable()) {
            http_thread.join();
        }
    }

    gr4cp::storage::InMemorySessionRepository repository;
    gr4cp::runtime::StubRuntimeManager runtime;
    TestBlockCatalogProvider blocks;
    EmptySchedulerCatalogProvider schedulers;
    gr4cp::app::SessionService sessions{repository, runtime};
    gr4cp::app::SessionStreamService streams;
    gr4cp::app::BlockCatalogService block_catalog{blocks};
    gr4cp::app::SchedulerCatalogService scheduler_catalog{schedulers};
    gr4cp::app::BlockSettingsService settings{sessions, runtime};
    gr4cp::api::WasmApi api{sessions, streams, block_catalog, scheduler_catalog, settings};
    gr4cp::api::HttpServer http_server{sessions, streams, block_catalog, scheduler_catalog, settings};
    std::jthread http_thread;
};

TEST_F(WasmApiTest, PortAndParameterDeclarationsMatchHttpForListAndDetail) {
    const auto port = http_server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    http_thread = std::jthread([this]() { http_server.listen_after_bind(); });
    httplib::Client client("127.0.0.1", port);
    for (const std::string path : {"/blocks", "/blocks/selector"}) {
        const auto http = client.Get(path);
        ASSERT_TRUE(http);
        ASSERT_EQ(http->status, 200);
        const auto wasm = api.dispatch("GET", path, "");
        ASSERT_EQ(wasm.status, 200);
        const auto body = Json::parse(wasm.body);
        EXPECT_EQ(body, Json::parse(http->body));
        const auto& block = path == "/blocks" ? body.at(0) : body;
        const auto& width = block.at("parameters").at(0);
        EXPECT_EQ(width.at("default"), 0);
        EXPECT_FALSE(width.contains("default_value"));
        EXPECT_FALSE(width.contains("runtime_default"));
        const auto& device = block.at("parameters").at(1);
        EXPECT_EQ(device.at("runtime_default"), true);
        EXPECT_TRUE(device.at("default").is_null());
        EXPECT_FALSE(width.contains("runtime_mutability"));
        EXPECT_EQ(width.at("declared_type"), "uint32");
        EXPECT_EQ(width.at("update_policy"), "topology");
        EXPECT_EQ(width.at("unit"), "ports");
        EXPECT_EQ(width.at("limits"), "under 32");
        EXPECT_EQ(width.at("minimum"), 0);
        EXPECT_EQ(width.at("minimum_excluded"), false);
        EXPECT_EQ(width.at("maximum"), 32);
        EXPECT_EQ(width.at("maximum_excluded"), true);
        EXPECT_EQ(width.at("one_of"), Json::array({0, 2, 8}));
        const auto& input = block.at("inputs").at(0);
        EXPECT_EQ(input.at("schema_version"), 1);
        EXPECT_EQ(input.at("collection_kind"), "dynamic");
        EXPECT_EQ(input.at("port_kind"), "stream");
        EXPECT_EQ(input.at("is_optional"), false);
        EXPECT_EQ(input.at("is_synchronous"), false);
        EXPECT_FALSE(input.contains("fixed_extent"));
        const auto& output = block.at("outputs").at(0);
        EXPECT_EQ(output.at("collection_kind"), "fixed");
        EXPECT_EQ(output.at("fixed_extent"), 0);
        EXPECT_FALSE(output.contains("count_source"));
        EXPECT_EQ(input.at("count_source"), "setting");
        EXPECT_EQ(input.at("size_parameter"), "width");
        EXPECT_EQ(input.at("expected_port_count"), 3);
        EXPECT_EQ(input.at("current_port_count"), 0);
        EXPECT_EQ(input.at("max_port_count"), 32);
        EXPECT_FALSE(input.contains("min_port_count"));
    }
}

TEST_F(WasmApiTest, HealthIdentityIsAStableUuidAcrossDispatchers) {
    const auto health = api.dispatch("GET", "/healthz", "");
    ASSERT_EQ(health.status, 200);
    const auto body = Json::parse(health.body);
    EXPECT_EQ(body.at("ok"), true);
    const auto identity = body.at("server_instance_id").get<std::string>();
    EXPECT_TRUE(std::regex_match(identity, std::regex{
        "[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"}));
    EXPECT_EQ(api.dispatch("GET", "/healthz", "").body, health.body);

    gr4cp::api::WasmApi another{sessions, streams, block_catalog, scheduler_catalog, settings};
    EXPECT_EQ(another.dispatch("GET", "/healthz", "").body, health.body);
}

TEST_F(WasmApiTest, HealthAndEverySessionResponseShareHttpIdentityAndSerialization) {
    const auto port = http_server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    http_thread = std::jthread([this]() { http_server.listen_after_bind(); });
    httplib::Client client("127.0.0.1", port);
    const auto http_health = client.Get("/healthz");
    ASSERT_TRUE(http_health);
    ASSERT_EQ(http_health->status, 200);
    const auto health = Json::parse(api.dispatch("GET", "/healthz", "").body);
    EXPECT_EQ(Json::parse(http_health->body), health);

    const auto created = api.dispatch("POST", "/sessions", R"({"name":"identity-check","grc":"graph"})");
    ASSERT_EQ(created.status, 201);
    auto session = Json::parse(created.body);
    EXPECT_FALSE(session.contains("completion_reason"));
    EXPECT_FALSE(session.contains("execution_id"));
    const auto id = session.at("id").get<std::string>();
    const auto path = "/sessions/" + id;
    EXPECT_EQ(session.at("server_instance_id"), health.at("server_instance_id"));

    const auto expect_matching_session = [&]() {
        const auto http_session = client.Get(path);
        ASSERT_TRUE(http_session);
        ASSERT_EQ(http_session->status, 200);
        const auto detail = api.dispatch("GET", path, "");
        ASSERT_EQ(detail.status, 200);
        EXPECT_EQ(Json::parse(detail.body), session);
        EXPECT_EQ(Json::parse(http_session->body), session);
        const auto listed = api.dispatch("GET", "/sessions", "");
        ASSERT_EQ(listed.status, 200);
        EXPECT_EQ(Json::parse(listed.body), Json::array({session}));
    };
    expect_matching_session();

    std::string previous_execution;
    for (const auto* action : {"start", "stop", "restart"}) {
        const auto response = api.dispatch("POST", path + "/" + action, "");
        ASSERT_EQ(response.status, 200) << response.body;
        session = Json::parse(response.body);
        EXPECT_EQ(session.at("server_instance_id"), health.at("server_instance_id"));
        const bool stopped = std::string_view(action) == "stop";
        EXPECT_EQ(session.contains("completion_reason"), stopped);
        const auto execution_id = session.at("execution_id").get<std::string>();
        EXPECT_FALSE(execution_id.empty());
        if (stopped) {
            EXPECT_EQ(session.at("completion_reason"), "stopped");
            EXPECT_EQ(execution_id, previous_execution);
        } else {
            EXPECT_NE(execution_id, previous_execution);
        }
        previous_execution = execution_id;
        expect_matching_session();
    }
}

// A start or a restart that stops on a setting is answered 409 with the code `settings_refused` and the key, and the
// session reads that error.
TEST_F(WasmApiTest, StartThatStopsOnASettingAnswers409WithTheKey) {
    SettingRefusingRuntimeManager refusing;
    gr4cp::app::SessionService refusing_sessions{repository, refusing};
    gr4cp::app::BlockSettingsService refusing_settings{refusing_sessions, refusing};
    gr4cp::api::WasmApi refusing_api{refusing_sessions, streams, block_catalog, scheduler_catalog, refusing_settings};

    const auto created = refusing_api.dispatch("POST", "/sessions", R"({"name":"refused","grc":"graph"})");
    ASSERT_EQ(created.status, 201) << created.body;
    const auto path = "/sessions/" + Json::parse(created.body).at("id").get<std::string>();

    for (const auto* action : {"start", "restart"}) {
        const auto response = refusing_api.dispatch("POST", path + "/" + action, "");
        EXPECT_EQ(response.status, 409) << action << ": " << response.body;
        const auto error = Json::parse(response.body).at("error");
        EXPECT_EQ(error.at("code"), "settings_refused") << response.body;
        const auto message = error.at("message").get<std::string>();
        EXPECT_NE(message.find("source0.gain: out of range [0, 1]: 2"), std::string::npos) << response.body;

        const auto read = refusing_api.dispatch("GET", path, "");
        ASSERT_EQ(read.status, 200) << read.body;
        const auto session = Json::parse(read.body);
        EXPECT_EQ(session.at("state"), "error") << read.body;
        EXPECT_EQ(session.at("last_error"), message) << read.body;
    }
}

// A name in a path is decoded once by the HTTP server, on a WebSocket upgrade and by the WebAssembly dispatcher: `%2B`
// and `+` name a plus sign, and `%25zz` names `%zz`.
TEST_F(WasmApiTest, NameInAPathIsDecodedOnceOnEveryRoute) {
    const auto port = http_server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    http_thread = std::jthread([this]() { http_server.listen_after_bind(); });
    httplib::Client client("127.0.0.1", port);
    const httplib::Headers upgrade{{"Connection", "Upgrade"},
                                   {"Upgrade", "websocket"},
                                   {"Sec-WebSocket-Version", "13"},
                                   {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}};

    const auto created = api.dispatch("POST", "/sessions", Json{{"grc", R"(blocks:
  - id: "sink"
    parameters:
      name: "sink0"
      stream:
        id: "a+b"
        transport: "http_poll"
        payload_format: "series"
)"}}.dump());
    ASSERT_EQ(created.status, 201) << created.body;
    const auto path = "/sessions/" + Json::parse(created.body).at("id").get<std::string>();
    ASSERT_EQ(api.dispatch("POST", path + "/start", "").status, 200);

    const auto found = client.Get(path + "/streams/a%2Bb/http");
    ASSERT_TRUE(found);
    EXPECT_EQ(found->status, 200) << found->body;
    EXPECT_EQ(api.dispatch("GET", path + "/streams/a%2Bb/http", "").status, 200);

    // No WebSocket stream has these names, and each answer ends in the name the route looked up.
    for (const auto& [sent, name] : {std::pair{"a%2Bb", "a+b"}, std::pair{"a+b", "a+b"}, std::pair{"x%25zz", "x%zz"}}) {
        const auto target = path + "/streams/" + sent + "/ws";
        const auto plain = client.Get(target);
        const auto upgraded = client.Get(target, upgrade);
        ASSERT_TRUE(plain) << sent;
        ASSERT_TRUE(upgraded) << sent;
        const auto dispatched = api.dispatch("GET", target, "");
        for (const auto& [status, body] : {std::pair{plain->status, plain->body},
                                           std::pair{upgraded->status, upgraded->body},
                                           std::pair{dispatched.status, dispatched.body}}) {
            EXPECT_EQ(status, 404) << sent << ": " << body;
            const auto message = Json::parse(body).at("error").at("message").get<std::string>();
            EXPECT_TRUE(message.ends_with(std::string(": ") + name)) << sent << ": " << message;
        }
    }

    for (const std::string target : {"/blocks/%zz", "/sessions/%zz"}) {
        const auto served = client.Get(target);
        ASSERT_TRUE(served) << target;
        EXPECT_EQ(served->status, 400) << served->body;
        EXPECT_EQ(api.dispatch("GET", target, "").status, 400) << target;
    }

    const auto served = client.Get("/blocks/x%25zz");
    ASSERT_TRUE(served);
    const auto dispatched = api.dispatch("GET", "/blocks/x%25zz", "");
    for (const auto& [status, body] : {std::pair{served->status, served->body}, std::pair{dispatched.status, dispatched.body}}) {
        EXPECT_EQ(status, 404) << body;
        EXPECT_EQ(Json::parse(body).at("error").at("code"), "block_not_found") << body;
    }
}

}  // namespace
