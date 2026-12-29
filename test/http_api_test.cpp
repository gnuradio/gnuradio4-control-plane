#include "gr4cp/api/http_server.hpp"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#ifdef __linux__
#include <pthread.h>
#endif

#include "gr4cp/app/block_catalog_service.hpp"
#include "gr4cp/app/block_settings_service.hpp"
#include "gr4cp/app/session_service.hpp"
#include "gr4cp/app/session_stream_service.hpp"
#include "gr4cp/catalog/block_catalog_provider.hpp"
#include "gr4cp/catalog/scheduler_catalog_provider.hpp"
#include "gr4cp/runtime/gr4_runtime_manager.hpp"
#include "gr4cp/runtime/runtime_manager.hpp"
#include "gr4cp/runtime/stream_binding_allocator.hpp"
#include "gr4cp/storage/in_memory_session_repository.hpp"
#include "test_blocks.hpp"
#include "test_plugin_loader.hpp"

#if defined(__SANITIZE_ADDRESS__)
#define GR4CP_TEST_ADDRESS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define GR4CP_TEST_ADDRESS_SANITIZER 1
#endif
#endif

#if defined(GR4CP_TEST_ADDRESS_SANITIZER)
// The sanitizer runtime's count of live heap bytes. GCC does not install <sanitizer/allocator_interface.h>.
extern "C" std::size_t __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace gr4cp::api {
struct HttpServerTestAccess {
    static std::size_t workers(const HttpServer& server) {
        return server.connection_worker_count();
    }
};
}  // namespace gr4cp::api

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
using tcp = asio::ip::tcp;

constexpr std::string_view kStudioSeriesSinkId = "gr::studio::StudioSeriesSink<float32>";
constexpr std::string_view kGenericStreamBlockId = "gr::testing::ManagedStreamBlock<float32>";
constexpr std::string_view kGenericSpectrumBlockId = "gr::testing::ManagedSpectrumBlock<float32>";
constexpr std::string_view kGenericMatrixBlockId = "gr::testing::ManagedMatrixBlock<float32>";
constexpr std::string_view kSeriesPayloadFormat = "series-window-json-v1";
constexpr std::string_view kSpectrumPayloadFormat = "dataset-xy-json-v1";
constexpr std::string_view kMatrixPayloadFormat = "waterfall-spectrum-json-v1";

bool block_is_registered(std::string_view block_id) {
    const auto available = gr4cp::test::plugin_loader()->availableBlocks();
    return std::ranges::any_of(available, [block_id](const auto& name) { return name == block_id; });
}

struct ProcessStatus {
    double resident_mb = 0.0;
    int threads = 0;
};

// Reads the process's resident memory and thread count from /proc/self/status.
ProcessStatus process_status() {
    ProcessStatus status;
    std::ifstream file("/proc/self/status");
    std::string line;
    while (std::getline(file, line)) {
        if (line.starts_with("VmRSS:")) {
            status.resident_mb = std::stod(line.substr(6)) / 1024.0;
        } else if (line.starts_with("Threads:")) {
            status.threads = std::stoi(line.substr(8));
        }
    }
    return status;
}

// Returns the bytes the process holds in live heap allocations, or nothing where no count is available. The
// sanitizer's count leaves out the freed blocks in its quarantine. glibc's count includes the small freed blocks each
// thread caches, up to about 240 KB a thread.
std::optional<std::size_t> live_heap_bytes() {
#if defined(GR4CP_TEST_ADDRESS_SANITIZER)
    return __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
    const auto info = ::mallinfo2();
    return info.uordblks + info.hblkhd;
#else
    return std::nullopt;
#endif
}

#ifdef __linux__
// The process's virtual size in bytes, from the VmSize line of /proc/self/status.
std::optional<std::size_t> process_virtual_size() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with("VmSize:")) {
            std::istringstream fields(line.substr(7));
            std::size_t kilobytes{};
            if (fields >> kilobytes) {
                return kilobytes * 1024U;
            }
        }
    }
    return std::nullopt;
}

// The stack size of a thread started with default attributes, as the server starts its connection threads.
std::optional<std::size_t> default_thread_stack_size() {
    std::optional<std::size_t> size;
    std::thread([&size]() {
        pthread_attr_t attributes;
        if (pthread_getattr_np(pthread_self(), &attributes) != 0) {
            return;
        }
        std::size_t stack_size{};
        if (pthread_attr_getstacksize(&attributes, &stack_size) == 0) {
            size = stack_size;
        }
        pthread_attr_destroy(&attributes);
    }).join();
    return size;
}
#endif

class TestBlockCatalogProvider final : public gr4cp::catalog::BlockCatalogProvider {
public:
    std::vector<gr4cp::domain::BlockDescriptor> list() const override {
        return {
            {
                .id = "gr::blocks::math::MathOpImpl<float32, std::plus<float32>>",
                .canonical_type = std::nullopt,
                .name = "Add<float32>",
                .category = "Math",
                .summary = std::string(4096U, 'A'),
                .inputs = {[] {
                    gr4cp::domain::BlockPortDescriptor port;
                    port.name = "in";
                    port.type = "float32";
                    port.cardinality_kind = gr4cp::domain::BlockPortCardinalityKind::Dynamic;
                    port.current_port_count = 2;
                    port.render_port_count = 2;
                    port.min_port_count = 1;
                    port.max_port_count = 32;
                    port.size_parameter = "n_inputs";
                    port.handle_name_template = "in#${index}";
                    return port;
                }()},
                .outputs = {{"out", "float32"}},
                .parameters = {[] {
                    gr4cp::domain::BlockParameterDescriptor parameter("scale", "float", false, 1.0, "Scale factor");
                    parameter.runtime_mutability = "mutable";
                    parameter.value_kind = "scalar";
                    parameter.ui_hint = "advanced";
                    return parameter;
                }()},
            },
            {
                .id = "blocks.math.add_dynamic",
                .canonical_type = std::nullopt,
                .name = "Add",
                .category = "Math",
                .summary = "Adds a dynamic number of float streams",
                .inputs = {[] {
                    gr4cp::domain::BlockPortDescriptor port;
                    port.name = "in";
                    port.type = "float";
                    port.cardinality_kind = gr4cp::domain::BlockPortCardinalityKind::Dynamic;
                    port.current_port_count = 3;
                    port.render_port_count = 3;
                    port.min_port_count = 1;
                    port.max_port_count = 32;
                    port.size_parameter = "n_inputs";
                    port.handle_name_template = "in#${index}";
                    return port;
                }()},
                .outputs = {{"out", "float"}},
                .parameters = {{"n_inputs", "int", false, 3, "Number of inputs"}},
            },
            {
                .id = "blocks.sources.signal_source_f",
                .canonical_type = std::nullopt,
                .name = "Signal Source",
                .category = "Sources",
                .summary = "",
                .inputs = {},
                .outputs = {{"out", "float"}},
                .parameters = {{"frequency", "float", false, 1000.0, ""}},
            },
            {
                .id = "blocks.math.add_ff",
                .canonical_type = std::nullopt,
                .name = "Add",
                .category = "Math",
                .summary = "Adds two float streams",
                .inputs = {{"in0", "float"}, {"in1", "float"}},
                .outputs = {{"out", "float"}},
                .parameters = {[] {
                    gr4cp::domain::BlockParameterDescriptor parameter("scale", "float", false, 1.0, "Scale factor");
                    parameter.runtime_mutability = "mutable";
                    parameter.value_kind = "scalar";
                    parameter.ui_hint = "advanced";
                    return parameter;
                }()},
            },
            {
                .id = "blocks.analog.wfm_rcv",
                .canonical_type = std::nullopt,
                .name = "WFM Receive",
                .category = "Analog",
                .summary = "",
                .inputs = {{"in", "complex"}},
                .outputs = {{"out", "float"}},
                .parameters = {},
            },
        };
    }
};

class TestSchedulerCatalogProvider final : public gr4cp::catalog::SchedulerCatalogProvider {
public:
    std::vector<gr4cp::domain::SchedulerDescriptor> list() const override {
        return {
            gr4cp::domain::SchedulerDescriptor{"gr::scheduler::SimpleSingle"},
            gr4cp::domain::SchedulerDescriptor{"gr::scheduler::SimpleMulti"},
            gr4cp::domain::SchedulerDescriptor{"gr::incubator::scheduler::BlockingBackoff"},
        };
    }
};

std::string authored_stream_graph(std::string_view block_id,
                                  std::string_view instance_name,
                                  std::string_view transport,
                                  std::string_view payload_format,
                                  std::optional<std::string_view> stream_id = std::nullopt) {
    auto stream_id_yaml = stream_id.has_value() ? "        id: \"" + std::string(*stream_id) + "\"\n" : "";
    return "blocks:\n"
           "  - id: \"" +
           std::string(block_id) +
           "\"\n"
           "    parameters:\n"
           "      name: \"" +
           std::string(instance_name) +
           "\"\n"
           "      stream:\n" +
           stream_id_yaml +
           "        transport: \"" + std::string(transport) + "\"\n"
           "        payload_format: \"" +
           std::string(payload_format) +
           "\"\n"
           "      update_ms: 250\n"
           "connections: []\n";
}

std::string compatibility_flattened_stream_graph() {
    return R"({
  "graph_name": "legacy_series",
  "source_format": "grc",
  "blocks": [
    {
      "instance_name": "series0",
      "block_type": "gr::testing::ManagedLegacyStreamBlock<float32>",
      "raw_parameters": {
        "transport": "http_poll",
        "payload_format": "series-window-json-v1",
        "endpoint": "http://127.0.0.1:18083/snapshot",
        "update_ms": 250
      }
    }
  ],
  "connections": []
})";
}

std::string authored_http_poll_graph() {
    return authored_stream_graph(kGenericStreamBlockId, "series0", "http_poll", kSeriesPayloadFormat);
}

std::string authored_websocket_graph() {
    return authored_stream_graph(kGenericStreamBlockId, "series0", "websocket", kSeriesPayloadFormat);
}

std::string alternate_websocket_graph() {
    return authored_stream_graph(kGenericSpectrumBlockId, "spectrum0", "websocket", kSpectrumPayloadFormat);
}

std::string alternate_http_poll_graph() {
    return authored_stream_graph(kGenericMatrixBlockId, "waterfall0", "http_poll", kMatrixPayloadFormat);
}

std::string matrix_websocket_graph() {
    return authored_stream_graph(kGenericMatrixBlockId, "waterfall0", "websocket", kMatrixPayloadFormat);
}

std::string unmanaged_graph() {
    return R"(blocks:
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections: []
)";
}

std::string partially_broken_managed_graph() {
    return "blocks:\n"
           "  - id: \"" +
           std::string(kGenericStreamBlockId) +
           "\"\n"
           "    parameters:\n"
           "      name: \"series0\"\n"
           "      stream:\n"
           "        transport: \"http_poll\"\n"
           "        payload_format: \"" +
           std::string(kSeriesPayloadFormat) +
           "\"\n"
           "      endpoint: \"http://127.0.0.1:18083/snapshot\"\n"
           "  - id: \"" +
           std::string(kGenericStreamBlockId) +
           "\"\n"
           "    parameters:\n"
           "      stream:\n"
           "        transport: \"http_poll\"\n"
           "        payload_format: \"" +
           std::string(kSeriesPayloadFormat) +
           "\"\n"
           "      endpoint: \"http://127.0.0.1:18084/snapshot\"\n"
           "connections: []\n";
}

std::string graph_without_stream_metadata() {
    return R"(blocks:
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "dataset0"
connections: []
)";
}

std::string unsupported_transport_graph() {
    return authored_stream_graph(kGenericSpectrumBlockId, "spectrum0", "grpc", kSpectrumPayloadFormat);
}

std::string compatibility_studio_http_poll_graph() {
    return R"(blocks:
  - id: "gr::blocks::basic::SignalGenerator<float32>"
    parameters:
      name: "src0"
      sample_rate: 1000.0
      chunk_size: 32
      signal_type: "sin"
      tone_frequency: 25.0
      amplitude: 1.0
      offset: 0.0
      phase: 0.0
  - id: "gr::studio::StudioSeriesSink<float32>"
    parameters:
      name: "series0"
      stream:
        transport: "http_poll"
        payload_format: "series-window-json-v1"
      update_ms: 250
      window_size: 64
      n_inputs: 1
connections:
  - ["src0", "out", "series0", "in#0"]
)";
}

void expect_single_stream_descriptor(const nlohmann::json& body,
                                     std::string_view id,
                                     std::string_view block_instance_name,
                                     std::string_view transport,
                                     std::string_view payload_format,
                                     const std::string& path) {
    ASSERT_TRUE(body.contains("streams"));
    ASSERT_TRUE(body["streams"].is_array());
    ASSERT_EQ(body["streams"].size(), 1U);
    const auto& stream = body["streams"][0];
    // compared as std::string: MSVC finds json == std::string_view ambiguous with the reversed string_view candidate
    EXPECT_EQ(stream["id"], std::string(id));
    EXPECT_EQ(stream["block_instance_name"], std::string(block_instance_name));
    EXPECT_EQ(stream["transport"], std::string(transport));
    EXPECT_EQ(stream["payload_format"], std::string(payload_format));
    EXPECT_EQ(stream["path"], path);
    EXPECT_EQ(stream["ready"], true);
}

class FakeWebSocketSource {
public:
    explicit FakeWebSocketSource(const gr4cp::domain::InternalStreamBinding& binding,
                                 bool read_after_handshake = false)
        : host_(binding.host),
          port_(binding.port),
          path_(binding.path),
          read_after_handshake_(read_after_handshake),
          acceptor_(io_context_) {
        beast::error_code error;
        const auto address = asio::ip::make_address(host_, error);
        if (error) {
            throw std::runtime_error("invalid websocket source host");
        }

        acceptor_.open(address.is_v6() ? tcp::v6() : tcp::v4(), error);
        if (error) {
            throw std::runtime_error("failed to open websocket source acceptor");
        }
        acceptor_.set_option(asio::socket_base::reuse_address(true), error);
        if (error) {
            throw std::runtime_error("failed to configure websocket source acceptor");
        }
        acceptor_.bind({address, static_cast<unsigned short>(port_)}, error);
        if (error) {
            throw std::runtime_error("failed to bind websocket source");
        }
        acceptor_.listen(asio::socket_base::max_listen_connections, error);
        if (error) {
            throw std::runtime_error("failed to listen websocket source");
        }
        acceptor_.non_blocking(true, error);
        if (error) {
            throw std::runtime_error("failed to set websocket source non-blocking mode");
        }

        thread_ = std::jthread([this]() { run(); });
    }

    ~FakeWebSocketSource() {
        stop();
    }

    void send_text(const std::string& payload) {
        std::shared_ptr<Connection> connection;
        {
            std::lock_guard lock(mutex_);
            connection = connection_;
        }
        if (!connection) {
            return;
        }

        if (read_after_handshake_) {
            // Keep automatic pong writes and data writes on the same executor.
            asio::post(io_context_, [connection, payload = std::make_shared<std::string>(payload)]() {
                connection->ws.text(true);
                connection->ws.async_write(asio::buffer(*payload),
                                           [connection, payload](beast::error_code, std::size_t) {});
            });
            return;
        }

        std::lock_guard write_lock(connection->write_mutex);
        beast::error_code error;
        connection->ws.text(true);
        connection->ws.write(asio::buffer(payload), error);
    }

    bool wait_for_connection(std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
        std::unique_lock lock(mutex_);
        return condition_.wait_for(lock, timeout, [this]() { return connection_ != nullptr; });
    }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        beast::error_code error;
        acceptor_.cancel(error);
        acceptor_.close(error);

        if (read_after_handshake_) {
            io_context_.stop();
            if (thread_.joinable()) {
                thread_.join();
            }
        }

        std::shared_ptr<Connection> connection;
        {
            std::lock_guard lock(mutex_);
            connection = connection_;
        }
        if (connection) {
            std::lock_guard write_lock(connection->write_mutex);
            connection->ws.next_layer().socket().shutdown(tcp::socket::shutdown_both, error);
            connection->ws.next_layer().socket().close(error);
        }

        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    struct Connection {
        explicit Connection(tcp::socket socket) : ws(std::move(socket)) {}

        websocket::stream<beast::tcp_stream> ws;
        beast::flat_buffer read_buffer;
        std::mutex write_mutex;
    };

    void read(const std::shared_ptr<Connection>& connection) {
        connection->ws.async_read(connection->read_buffer,
                                  [this, connection](beast::error_code error, std::size_t) {
                                      if (!error) {
                                          connection->read_buffer.consume(connection->read_buffer.size());
                                          read(connection);
                                      }
                                  });
    }

    void run() {
        while (!stopped_.load()) {
            beast::error_code error;
            tcp::socket socket(io_context_);
            acceptor_.accept(socket, error);
            if (error) {
                if (error == asio::error::would_block || error == asio::error::try_again) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                break;
            }

            beast::flat_buffer buffer;
            beast::http::request<beast::http::string_body> request;
            beast::http::read(socket, buffer, request, error);
            if (error || !websocket::is_upgrade(request) || request.target() != path_) {
                socket.shutdown(tcp::socket::shutdown_both, error);
                socket.close(error);
                continue;
            }

            auto connection = std::make_shared<Connection>(std::move(socket));
            connection->ws.accept(request, error);
            if (error) {
                continue;
            }

            {
                std::lock_guard lock(mutex_);
                connection_ = connection;
                condition_.notify_all();
            }

            if (read_after_handshake_) {
                read(connection);
                io_context_.run();
            } else {
                while (!stopped_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }

            {
                std::lock_guard lock(mutex_);
                if (connection_ == connection) {
                    connection_.reset();
                }
            }
            condition_.notify_all();
        }
    }

    std::string host_;
    int port_{};
    std::string path_;
    bool read_after_handshake_;
    asio::io_context io_context_{1};
    tcp::acceptor acceptor_;
    std::atomic<bool> stopped_{false};
    std::jthread thread_;
    std::mutex mutex_;
    std::condition_variable condition_;
    std::shared_ptr<Connection> connection_;
};

class HttpApiTest : public ::testing::Test {
protected:
    class FakeRuntimeManager final : public gr4cp::runtime::RuntimeManager {
    public:
        ~FakeRuntimeManager() override {
            for (auto& [_, source] : websocket_sources) {
                if (source) {
                    source->stop();
                }
            }
        }

        void prepare(const gr4cp::domain::Session& session) override {
            release_streams(session.id);
            if (const auto contract_error = gr4cp::domain::validate_stream_runtime_contract(session); contract_error.has_value()) {
                throw std::runtime_error(*contract_error);
            }
            const auto plan = gr4cp::domain::derive_stream_runtime_plan(session);
            if (!plan.has_value()) {
                return;
            }
            auto& bindings = stream_bindings[session.id];
            for (auto stream_plan : plan->streams) {
                auto internal = stream_plan.transport == "websocket" ? stream_allocator.allocate_websocket()
                                                                      : stream_allocator.allocate_http();
                stream_plan.ready = true;
                bindings.push_back(gr4cp::domain::RuntimeStreamBinding{
                    .plan = stream_plan,
                    .internal = internal,
                    .browser = gr4cp::domain::to_browser_stream_descriptor(stream_plan),
                });
                if (stream_plan.transport == "websocket") {
                    websocket_sources[session.id + "/" + stream_plan.stream_id] =
                        std::make_unique<FakeWebSocketSource>(internal, websocket_source_reads);
                }
            }
        }
        void start(const gr4cp::domain::Session& session) override { started.insert(session.id); }
        std::optional<std::string> stop(const gr4cp::domain::Session& session) override {
            {
                std::lock_guard lock(control_mutex_);
                stop_entered_.insert(session.id);
                control_condition_.notify_all();
            }

            std::unique_lock lock(control_mutex_);
            control_condition_.wait(lock, [this, &session]() { return blocked_stop_sessions_.count(session.id) == 0U; });
            if (stop_exception) {
                std::rethrow_exception(stop_exception);
            }
            release_streams(session.id);
            return std::nullopt;
        }
        void destroy(const gr4cp::domain::Session& session) override {
            release_streams(session.id);
            settings.erase(session.id);
            started.erase(session.id);
        }

        std::optional<gr4cp::domain::StreamRuntimePlan> active_stream_plan(const gr4cp::domain::Session& session) override {
            if (on_stream_lookup) {
                on_stream_lookup();
            }
            const auto it = stream_bindings.find(session.id);
            if (it == stream_bindings.end() || it->second.empty()) {
                return std::nullopt;
            }
            gr4cp::domain::StreamRuntimePlan plan;
            for (const auto& binding : it->second) {
                plan.streams.push_back(binding.plan);
            }
            return plan;
        }

        gr4cp::runtime::HttpStreamResponse fetch_http_stream(const gr4cp::domain::Session& session,
                                                             const std::string& stream_id) override {
            const auto it = stream_bindings.find(session.id);
            if (it == stream_bindings.end()) {
                throw std::runtime_error("session stream resources are not available");
            }
            for (const auto& binding : it->second) {
                if (binding.plan.stream_id != stream_id || binding.plan.transport == "websocket") {
                    continue;
                }
                const auto payload_it = stream_payloads.find(session.id + "/" + stream_id);
                return gr4cp::runtime::HttpStreamResponse{
                    .status = 200,
                    .body = payload_it == stream_payloads.end() ? R"({"stream":"ok"})" : payload_it->second,
                    .content_type = "application/json",
                };
            }
            throw std::runtime_error("stream not found in active session resources: " + stream_id);
        }

        gr4cp::runtime::WebSocketStreamRoute resolve_websocket_stream(const gr4cp::domain::Session& session,
                                                                      const std::string& stream_id) override {
            const auto it = stream_bindings.find(session.id);
            if (it == stream_bindings.end()) {
                throw std::runtime_error("session stream resources are not available");
            }
            for (const auto& binding : it->second) {
                if (binding.plan.stream_id == stream_id && binding.plan.transport == "websocket") {
                    return gr4cp::runtime::WebSocketStreamRoute{.internal = binding.internal};
                }
            }
            throw std::runtime_error("stream not found in active session resources: " + stream_id);
        }

        void set_block_settings(const gr4cp::domain::Session& session,
                                const std::string& block_unique_name,
                                const gr::property_map& patch,
                                gr4cp::runtime::BlockSettingsMode mode) override {
            set_calls++;
            last_session_id = session.id;
            last_block = block_unique_name;
            last_mode = mode;
            last_patch = patch;
            if (set_exception) {
                std::rethrow_exception(set_exception);
            }
            auto& block_settings = settings[session.id][block_unique_name];
            for (const auto& [key, value] : patch) {
                block_settings.insert_or_assign(key, value);
            }
        }

        gr::property_map get_block_settings(const gr4cp::domain::Session& session,
                                            const std::string& block_unique_name) override {
            get_calls++;
            last_session_id = session.id;
            last_block = block_unique_name;
            if (get_exception) {
                std::rethrow_exception(get_exception);
            }
            if (!started.contains(session.id)) {
                throw gr4cp::runtime::SessionNotRunningError("session runtime is not running");
            }
            return settings[session.id][block_unique_name];
        }

        gr4cp::runtime::RunObservation observe(const gr4cp::domain::Session&) override { return {}; }

        std::unordered_set<std::string> started;  // sessions with a run in progress or an ended run, whose settings answer reads
        int set_calls{};
        int get_calls{};
        std::string last_session_id;
        std::string last_block;
        gr4cp::runtime::BlockSettingsMode last_mode{gr4cp::runtime::BlockSettingsMode::Staged};
        gr::property_map last_patch;
        std::unordered_map<std::string, std::unordered_map<std::string, gr::property_map>> settings;
        std::exception_ptr set_exception;
        std::exception_ptr get_exception;
        std::exception_ptr stop_exception;
        std::function<void()> on_stream_lookup;
        gr4cp::runtime::StreamBindingAllocator stream_allocator;
        std::unordered_map<std::string, std::vector<gr4cp::domain::RuntimeStreamBinding>> stream_bindings;
        std::unordered_map<std::string, std::string> stream_payloads;
        std::unordered_map<std::string, std::unique_ptr<FakeWebSocketSource>> websocket_sources;
        bool websocket_source_reads{false};

        std::optional<int> internal_port_for(const std::string& session_id, const std::string& stream_id) const {
            const auto it = stream_bindings.find(session_id);
            if (it == stream_bindings.end()) {
                return std::nullopt;
            }
            for (const auto& binding : it->second) {
                if (binding.plan.stream_id == stream_id) {
                    return binding.internal.port;
                }
            }
            return std::nullopt;
        }

        bool has_stream_bindings(const std::string& session_id) const {
            const auto it = stream_bindings.find(session_id);
            return it != stream_bindings.end() && !it->second.empty();
        }

        void send_websocket_text(const std::string& session_id, const std::string& stream_id, const std::string& payload) {
            const auto it = websocket_sources.find(session_id + "/" + stream_id);
            if (it != websocket_sources.end() && it->second) {
                it->second->send_text(payload);
            }
        }

        bool wait_for_websocket_connection(const std::string& session_id,
                                           const std::string& stream_id,
                                           std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
            const auto it = websocket_sources.find(session_id + "/" + stream_id);
            return it != websocket_sources.end() && it->second && it->second->wait_for_connection(timeout);
        }

        void block_stop_for(const std::string& session_id) {
            std::lock_guard lock(control_mutex_);
            blocked_stop_sessions_.insert(session_id);
            stop_entered_.erase(session_id);
        }

        void release_stop_for(const std::string& session_id) {
            std::lock_guard lock(control_mutex_);
            blocked_stop_sessions_.erase(session_id);
            control_condition_.notify_all();
        }

        bool wait_for_stop_entry(const std::string& session_id,
                                 std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
            std::unique_lock lock(control_mutex_);
            return control_condition_.wait_for(lock, timeout, [&]() { return stop_entered_.count(session_id) > 0U; });
        }

    private:
        void release_streams(const std::string& session_id) {
            const auto it = stream_bindings.find(session_id);
            if (it == stream_bindings.end()) {
                return;
            }
            for (const auto& binding : it->second) {
                const auto websocket_it = websocket_sources.find(session_id + "/" + binding.plan.stream_id);
                if (websocket_it != websocket_sources.end()) {
                    websocket_it->second->stop();
                    websocket_sources.erase(websocket_it);
                }
                stream_allocator.release(binding.internal);
            }
            stream_bindings.erase(it);
        }

        std::mutex control_mutex_;
        std::condition_variable control_condition_;
        std::unordered_set<std::string> blocked_stop_sessions_;
        std::unordered_set<std::string> stop_entered_;
    };

    static std::string url_encode(std::string_view value) {
        std::ostringstream encoded;
        encoded << std::uppercase << std::hex;
        for (const char ch : value) {
            const auto byte = static_cast<unsigned char>(ch);
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' ||
                ch == '_' || ch == '.' || ch == '~') {
                encoded << ch;
            } else {
                encoded << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(byte);
            }
        }
        return encoded.str();
    }

    void wait_for_server_ready() {
        httplib::Client probe("127.0.0.1", port);
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (const auto response = probe.Get("/healthz"); response && response->status == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        FAIL() << "server did not become ready";
    }

    void SetUp() override {
        server = std::make_unique<gr4cp::api::HttpServer>(service,
                                                          session_stream_service,
                                                          block_catalog_service,
                                                          scheduler_catalog_service,
                                                          block_settings_service);
        port = server->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        server_thread = std::jthread([this]() { server->listen_after_bind(); });
        wait_for_server_ready();
        client = std::make_unique<httplib::Client>("127.0.0.1", port);
    }

    void TearDown() override {
        if (server) {
            server->stop();
        }
        if (server_thread.joinable()) {
            server_thread.join();
        }
    }

    bool wait_for_workers(std::size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        do {
            if (gr4cp::api::HttpServerTestAccess::workers(*server) == count) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }

    static nlohmann::json parse_json(const httplib::Result& response) {
        EXPECT_TRUE(response);
        return nlohmann::json::parse(response->body);
    }

    static void expect_json_content_type(const httplib::Result& response) {
        ASSERT_TRUE(response);
        EXPECT_EQ(response->get_header_value("Content-Type"), "application/json");
    }

    nlohmann::json create_session_via_api() {
        const auto response = client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json");
        EXPECT_TRUE(response);
        EXPECT_EQ(response->status, 201);
        return parse_json(response);
    }

    nlohmann::json create_session_with_graph(const std::string& grc) {
        const auto response = client->Post("/sessions",
                                           (R"({"name":"demo","grc":)" + nlohmann::json(grc).dump() + "}").c_str(),
                                           "application/json");
        EXPECT_TRUE(response);
        EXPECT_EQ(response->status, 201);
        return parse_json(response);
    }

    std::string create_running_session() {
        const auto created = create_session_via_api();
        const auto id = created["id"].get<std::string>();
        const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
        EXPECT_TRUE(started);
        EXPECT_EQ(started->status, 200);
        return id;
    }

    httplib::Result post_with_fresh_client(const std::string& path, const std::string& body = "") {
        httplib::Client local_client("127.0.0.1", port);
        return local_client.Post(path.c_str(), body, "application/json");
    }

    websocket::stream<beast::tcp_stream> connect_websocket(const std::string& path) {
        tcp::resolver resolver(ws_io_context_);
        websocket::stream<beast::tcp_stream> stream(ws_io_context_);
        const auto endpoint = resolver.resolve("127.0.0.1", std::to_string(port));
        beast::get_lowest_layer(stream).connect(endpoint);
        stream.handshake("127.0.0.1:" + std::to_string(port), path);
        return stream;
    }

    tcp::socket connect_raw_client() {
        tcp::socket socket(ws_io_context_);
        socket.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)));
        return socket;
    }

    // Stops the server on another thread and reports whether stop returned within the bound. The clients'
    // sockets close before this returns. A stop that waits on them then ends either way.
    bool stop_returns_while_clients_stay_open(std::vector<tcp::socket>& clients, const std::chrono::milliseconds bound) {
        // The server accepts connections in order. Once a later request is served, it has accepted every client.
        const auto served = client->Get("/healthz");
        EXPECT_TRUE(served && served->status == 200);

        auto stopped = std::async(std::launch::async, [this]() { server->stop(); });
        const bool returned = stopped.wait_for(bound) == std::future_status::ready;
        for (auto& socket : clients) {
            beast::error_code error;
            socket.shutdown(tcp::socket::shutdown_both, error);
            socket.close(error);
        }
        stopped.get();
        return returned;
    }

    static std::string read_websocket_text(websocket::stream<beast::tcp_stream>& stream) {
        beast::flat_buffer buffer;
        stream.read(buffer);
        return beast::buffers_to_string(buffer.data());
    }

    void expect_websocket_survives_quiet_source(bool source_reads) {
        runtime_manager.websocket_source_reads = source_reads;
        const auto created = create_session_with_graph(authored_websocket_graph());
        const auto id = created["id"].get<std::string>();
        ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
        auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
        ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));

        runtime_manager.send_websocket_text(id, "series0", R"({"samples":[1]})");
        ASSERT_EQ(read_websocket_text(stream), R"({"samples":[1]})");

        // Keep reading throughout the quiet period so the browser answers pings.
        // The source is silent beyond the bridge's 10-second browser idle timeout.
        beast::flat_buffer buffer;
        beast::error_code read_error;
        bool read_completed = false;
        bool second_message_sent = false;
        asio::steady_timer quiet_period(ws_io_context_, std::chrono::seconds(15));
        asio::steady_timer deadline(ws_io_context_, std::chrono::seconds(20));
        quiet_period.async_wait([&](beast::error_code error) {
            if (!error) {
                second_message_sent = true;
                runtime_manager.send_websocket_text(id, "series0", R"({"samples":[2]})");
            }
        });
        deadline.async_wait([&](beast::error_code error) {
            if (!error) {
                beast::error_code ignored;
                stream.next_layer().socket().close(ignored);
            }
        });
        stream.async_read(buffer, [&](beast::error_code error, std::size_t) {
            read_completed = true;
            read_error = error;
            quiet_period.cancel();
            deadline.cancel();
        });
        ws_io_context_.run();

        EXPECT_TRUE(read_completed);
        ASSERT_FALSE(read_error) << read_error.message();
        EXPECT_TRUE(second_message_sent);
        EXPECT_TRUE(stream.is_open());
        EXPECT_EQ(beast::buffers_to_string(buffer.data()), R"({"samples":[2]})");
    }

    static bool wait_for_websocket_close(websocket::stream<beast::tcp_stream>& stream,
                                         std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
        beast::flat_buffer buffer;
        beast::error_code error;
        beast::get_lowest_layer(stream).expires_after(timeout);
        stream.read(buffer, error);
        beast::get_lowest_layer(stream).expires_never();
        return static_cast<bool>(error);
    }

    std::unique_ptr<gr4cp::api::HttpServer> server;
    gr4cp::storage::InMemorySessionRepository repository;
    FakeRuntimeManager runtime_manager;
    TestBlockCatalogProvider block_catalog_provider;
    TestSchedulerCatalogProvider scheduler_catalog_provider;
    gr4cp::app::SessionService service{repository, runtime_manager};
    gr4cp::app::SessionStreamService session_stream_service;
    gr4cp::app::BlockSettingsService block_settings_service{service, runtime_manager};
    gr4cp::app::BlockCatalogService block_catalog_service{block_catalog_provider};
    gr4cp::app::SchedulerCatalogService scheduler_catalog_service{scheduler_catalog_provider};
    int port{};
    std::jthread server_thread;
    std::unique_ptr<httplib::Client> client;
    asio::io_context ws_io_context_{1};
};

class RealRuntimeHttpApiTest : public ::testing::Test {
protected:
    void wait_for_server_ready() {
        httplib::Client probe("127.0.0.1", port);
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (const auto response = probe.Get("/healthz"); response && response->status == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        FAIL() << "server did not become ready";
    }

    void SetUp() override {
        try {
            auto probe = gr4cp::domain::Session{};
            probe.id = "probe";
            probe.name = "probe";
            probe.grc_content = unmanaged_graph();
            probe.state = gr4cp::domain::SessionState::Stopped;
            probe.created_at = std::chrono::system_clock::now();
            probe.updated_at = probe.created_at;
            runtime_manager.prepare(probe);
            runtime_manager.destroy(probe);
        } catch (const std::exception& error) {
            GTEST_SKIP() << "GNU Radio 4 runtime unavailable: " << error.what();
        }

        server = std::make_unique<gr4cp::api::HttpServer>(service,
                                                          session_stream_service,
                                                          block_catalog_service,
                                                          scheduler_catalog_service,
                                                          block_settings_service);
        port = server->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        server_thread = std::jthread([this]() { server->listen_after_bind(); });
        wait_for_server_ready();
        client = std::make_unique<httplib::Client>("127.0.0.1", port);
    }

    void TearDown() override {
        if (server) {
            server->stop();
        }
        if (server_thread.joinable()) {
            server_thread.join();
        }
    }

    static nlohmann::json parse_json(const httplib::Result& response) {
        EXPECT_TRUE(response);
        return nlohmann::json::parse(response->body);
    }

    nlohmann::json create_session_with_graph(const std::string& grc) {
        const auto response = client->Post("/sessions",
                                           (R"({"name":"demo","grc":)" + nlohmann::json(grc).dump() + "}").c_str(),
                                           "application/json");
        EXPECT_TRUE(response);
        EXPECT_EQ(response->status, 201);
        return parse_json(response);
    }

    // Returns true when an empty settings update of `block` through the runtime manager fails as not running within ten
    // seconds, as it does for a run that is ending. The session service reads nothing meanwhile, and the session still
    // reads running.
    bool wait_until_run_is_ending(const std::string& id, const std::string& block) {
        gr4cp::domain::Session session;
        session.id = id;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                runtime_manager.set_block_settings(session, block, {}, gr4cp::runtime::BlockSettingsMode::Staged);
            } catch (const gr4cp::runtime::SessionNotRunningError&) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    std::unique_ptr<gr4cp::api::HttpServer> server;
    gr4cp::storage::InMemorySessionRepository repository;
    gr4cp::runtime::Gr4RuntimeManager runtime_manager{gr4cp::test::plugin_loader()};
    TestBlockCatalogProvider block_catalog_provider;
    TestSchedulerCatalogProvider scheduler_catalog_provider;
    gr4cp::app::SessionService service{repository, runtime_manager};
    gr4cp::app::SessionStreamService session_stream_service;
    gr4cp::app::BlockSettingsService block_settings_service{service, runtime_manager};
    gr4cp::app::BlockCatalogService block_catalog_service{block_catalog_provider};
    gr4cp::app::SchedulerCatalogService scheduler_catalog_service{scheduler_catalog_provider};
    int port{};
    std::jthread server_thread;
    std::unique_ptr<httplib::Client> client;
};

TEST_F(HttpApiTest, CompletedWorkersAreReapedWithoutAnotherRequest) {
    for (int i = 0; i < 500; ++i) {
        const auto response = client->Get("/healthz");
        ASSERT_TRUE(response);
        ASSERT_EQ(response->status, 200);
    }
    EXPECT_TRUE(wait_for_workers(0));
}

TEST_F(HttpApiTest, ConcurrentAndDisconnectedWorkersAreReaped) {
    std::vector<std::future<void>> clients;
    for (int i = 0; i < 16; ++i) {
        clients.push_back(std::async(std::launch::async, [this] {
            httplib::Client local("127.0.0.1", port);
            for (int j = 0; j < 20; ++j) {
                const auto response = local.Get("/healthz");
                ASSERT_TRUE(response);
                ASSERT_EQ(response->status, 200) << response->body;
                asio::io_context context;
                tcp::socket disconnected(context);
                disconnected.connect({asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)});
                asio::write(disconnected, asio::buffer(std::string("GET /healthz HTTP/1.1\r\n")));
            }
        }));
    }
    for (auto& request : clients) request.get();
    // A final response fences acceptance of earlier connect/disconnect bursts.
    ASSERT_TRUE(client->Get("/healthz"));
    EXPECT_TRUE(wait_for_workers(0));
}

TEST_F(HttpApiTest, SlowHttpWorkerSurvivesReapingAndStopCancelsReadWithinDeadline) {
    asio::io_context context;
    tcp::socket slow(context);
    slow.connect({asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)});
    asio::write(slow, asio::buffer(std::string("GET /healthz HTTP/1.1\r\n")));
    for (int i = 0; i < 30; ++i) ASSERT_TRUE(client->Get("/healthz"));
    EXPECT_TRUE(wait_for_workers(1));
    auto stopped = std::async(std::launch::async, [this] { server->stop(); });
    EXPECT_EQ(stopped.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    slow.close();
    EXPECT_EQ(stopped.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    stopped.get();
    EXPECT_EQ(gr4cp::api::HttpServerTestAccess::workers(*server), 0U);
}

TEST_F(HttpApiTest, SlowHandlerAndClientDisconnectDoNotBlockOtherReclamation) {
    const auto id = create_running_session();
    runtime_manager.block_stop_for(id);
    auto pending = std::async(std::launch::async, [this, id] { return post_with_fresh_client("/sessions/" + id + "/stop"); });
    const bool entered = runtime_manager.wait_for_stop_entry(id);
    EXPECT_TRUE(entered);
    for (int i = 0; i < 30; ++i) EXPECT_TRUE(client->Get("/healthz"));
    EXPECT_TRUE(wait_for_workers(1));
    runtime_manager.release_stop_for(id);
    EXPECT_TRUE(pending.get());
    EXPECT_TRUE(wait_for_workers(0));

    const auto other = create_running_session();
    runtime_manager.block_stop_for(other);
    asio::io_context context;
    tcp::socket disconnected(context);
    disconnected.connect({asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)});
    asio::write(disconnected, asio::buffer("POST /sessions/" + other + "/stop HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n"));
    EXPECT_TRUE(runtime_manager.wait_for_stop_entry(other));
    disconnected.close();
    runtime_manager.release_stop_for(other);
    EXPECT_TRUE(wait_for_workers(0));
}

TEST_F(HttpApiTest, FailedRequestWorkersAreReaped) {
    const auto id = create_running_session();
    runtime_manager.stop_exception = std::make_exception_ptr(std::runtime_error("worker reclamation test"));
    const auto response = post_with_fresh_client("/sessions/" + id + "/stop");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_TRUE(wait_for_workers(0));
    EXPECT_TRUE(client->Get("/healthz"));
    EXPECT_TRUE(wait_for_workers(0));
}

TEST_F(HttpApiTest, WebsocketSurvivesReapingThenServerStopJoinsItsWorker) {
    const auto id = create_session_with_graph(authored_websocket_graph())["id"].get<std::string>();
    ASSERT_TRUE(post_with_fresh_client("/sessions/" + id + "/start"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));
    for (int round = 0; round < 20; ++round) {
        for (int i = 0; i < 100; ++i) ASSERT_TRUE(client->Get("/healthz"));
        EXPECT_TRUE(wait_for_workers(1));
        runtime_manager.send_websocket_text(id, "series0", "still connected " + std::to_string(round));
        EXPECT_EQ(read_websocket_text(stream), "still connected " + std::to_string(round));
    }
    server->stop();
    EXPECT_TRUE(wait_for_websocket_close(stream));
    EXPECT_EQ(gr4cp::api::HttpServerTestAccess::workers(*server), 0U);
}

TEST_F(HttpApiTest, DestructionCancelsActiveReadAndJoinsListenerWithinDeadline) {
    asio::io_context context;
    tcp::socket slow(context);
    slow.connect({asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(port)});
    asio::write(slow, asio::buffer(std::string("GET /healthz HTTP/1.1\r\n")));
    // Fence acceptance: exclude the fixture's completed readiness worker.
    ASSERT_TRUE(client->Get("/healthz"));
    EXPECT_TRUE(wait_for_workers(1));
    // Move ownership only after listen_after_bind() is running.
    auto destroy = std::async(std::launch::async, [owned = std::move(server)]() mutable { owned.reset(); });
    EXPECT_EQ(destroy.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    slow.close();
    EXPECT_EQ(destroy.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    destroy.get();
    server_thread.join();
}

TEST_F(HttpApiTest, StopDuringConnectionChurnJoinsEveryRegisteredWorker) {
    std::atomic<bool> finish{false};
    std::atomic<int> responses{0};
    std::vector<std::jthread> callers;
    for (int i = 0; i < 8; ++i) {
        callers.emplace_back([&] {
            httplib::Client local("127.0.0.1", port);
            local.set_connection_timeout(0, 200000);
            local.set_read_timeout(0, 200000);
            while (!finish.load()) {
                if (auto response = local.Get("/healthz"); response && response->status == 200) ++responses;
            }
        });
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (responses.load() < 16 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(responses.load(), 16);
    server->stop();
    finish.store(true);
    callers.clear();
    server_thread.join();
    EXPECT_EQ(gr4cp::api::HttpServerTestAccess::workers(*server), 0U);
}

TEST_F(HttpApiTest, DestructionClosesActiveWebsocketAndWaitsForListener) {
    const auto id = create_session_with_graph(authored_websocket_graph())["id"].get<std::string>();
    ASSERT_TRUE(post_with_fresh_client("/sessions/" + id + "/start"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));
    runtime_manager.send_websocket_text(id, "series0", "before destruction");
    EXPECT_EQ(read_websocket_text(stream), "before destruction");
    EXPECT_TRUE(wait_for_workers(1));
    server.reset();
    server_thread.join();
    EXPECT_TRUE(wait_for_websocket_close(stream));
}

TEST_F(HttpApiTest, RepeatedServerLifetimesReclaimCompletedWorkers) {
    for (int cycle = 0; cycle < 5; ++cycle) {
        for (int i = 0; i < 20; ++i) ASSERT_TRUE(client->Get("/healthz"));
        EXPECT_TRUE(wait_for_workers(0));
        TearDown();
        server.reset();
        SetUp();
    }
}

TEST_F(HttpApiTest, PostSessionsSuccess) {
    const auto response = client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 201);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    EXPECT_TRUE(body["id"].get<std::string>().starts_with("sess_"));
    EXPECT_EQ(body["name"], "demo");
    EXPECT_EQ(body["state"], "stopped");
    EXPECT_TRUE(body["last_error"].is_null());
    EXPECT_TRUE(body.contains("created_at"));
    EXPECT_TRUE(body.contains("updated_at"));
    EXPECT_FALSE(body.contains("grc_content"));
}

TEST_F(RealRuntimeHttpApiTest, PostBlockSettingsImmediateModeUsesImmediateEndpoint) {
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr::blocks::basic::SignalGenerator<float32>"
    parameters:
      name: "sig0"
      sample_rate: 1000.0
      chunk_size: 32
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["sig0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);

    const auto response = client->Post(("/sessions/" + id + "/blocks/sig0/settings?mode=immediate").c_str(),
                                       R"({"amplitude":0.5})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(parse_json(response)["applied_via"], "settings");

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->status, 200);
}

TEST_F(RealRuntimeHttpApiTest, CompatibilityStudioSinkHttpRouteReachesRealRuntimeStream) {
    if (!block_is_registered(kStudioSeriesSinkId)) {
        GTEST_SKIP() << "block not registered: " << kStudioSeriesSinkId;
    }

    const auto created = create_session_with_graph(compatibility_studio_http_poll_graph());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    ASSERT_EQ(detail->status, 200);
    const auto detail_body = parse_json(detail);
    ASSERT_TRUE(detail_body.contains("streams"));
    ASSERT_EQ(detail_body["streams"].size(), 1U);
    EXPECT_EQ(detail_body["streams"][0]["id"], "series0");
    EXPECT_EQ(detail_body["streams"][0]["transport"], "http_poll");
    EXPECT_EQ(detail_body["streams"][0]["path"], "/sessions/" + id + "/streams/series0/http");

    const auto route = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 200);
    EXPECT_EQ(route->get_header_value("Content-Type"), "application/json");
    const auto body = nlohmann::json::parse(route->body);
    EXPECT_EQ(body["sample_type"], "float32");
    EXPECT_EQ(body["layout"], "channels_first");
    EXPECT_TRUE(body["channels"].get<int>() >= 1);
    EXPECT_TRUE(body["samples_per_channel"].get<int>() >= 0);
    ASSERT_TRUE(body["data"].is_array());
    ASSERT_FALSE(body["data"].empty());
}

TEST_F(RealRuntimeHttpApiTest, FlatStreamMetadataStartsComplexStudioSinkWithoutBecomingBlockSettings) {
    constexpr std::string_view complex_sink = "gr::studio::StudioSeriesSink<complex<float32>>";
    if (!block_is_registered(complex_sink)) {
        GTEST_SKIP() << "block not registered: " << complex_sink;
    }
    auto graph = compatibility_studio_http_poll_graph();
    const auto replace = [&](std::string_view before, std::string_view after) {
        const auto position = graph.find(before);
        ASSERT_NE(position, std::string::npos);
        graph.replace(position, before.size(), after);
    };
    replace("SignalGenerator<float32>", "SignalGenerator<complex<float32>>");
    replace("StudioSeriesSink<float32>", complex_sink.substr(std::string_view("gr::studio::").size()));
    replace("      stream:\n        transport: \"http_poll\"\n        payload_format: \"series-window-json-v1\"",
            "      stream_id: \"series0\"\n      transport: \"http_poll\"\n      payload_format: \"series-window-json-v1\"");
    const auto created = create_session_with_graph(graph);
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200) << started->body;
    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    const auto body = parse_json(detail);
    ASSERT_EQ(body["streams"].size(), 1U);
    EXPECT_EQ(body["streams"][0]["payload_format"], "series-window-json-v1");
    const auto stream = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(stream);
    EXPECT_EQ(stream->status, 200);
}

TEST_F(RealRuntimeHttpApiTest, CompatibilityStudioSinkStopRemovesBrowserRoute) {
    if (!block_is_registered(kStudioSeriesSinkId)) {
        GTEST_SKIP() << "block not registered: " << kStudioSeriesSinkId;
    }

    const auto created = create_session_with_graph(compatibility_studio_http_poll_graph());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);

    const auto before_stop = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(before_stop);
    EXPECT_EQ(before_stop->status, 200);

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto after_stop = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(after_stop);
    EXPECT_EQ(after_stop->status, 409);
}

TEST_F(RealRuntimeHttpApiTest, DeleteOfARunThatFailedUnreadRemovesTheSession) {
    gr4cp::test::register_test_blocks();
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::FailingSource"
    parameters:
      name: "failing0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["failing0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "failing0"));

    const auto removed = client->Delete(("/sessions/" + id).c_str());
    ASSERT_TRUE(removed);
    EXPECT_EQ(removed->status, 204) << removed->body;

    const auto read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(read);
    EXPECT_EQ(read->status, 404);
}

TEST_F(RealRuntimeHttpApiTest, SettingsOfAFiniteRunThatEndedUnreadAreRefused) {
    gr4cp::test::register_test_blocks();
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::FiniteSource"
    parameters:
      name: "finite0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["finite0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "finite0"));

    const auto response = client->Post(("/sessions/" + id + "/blocks/finite0/settings").c_str(),
                                       R"({"n_samples":8})",
                                       "application/json");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 409) << response->body;

    std::string state;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        const auto read = client->Get(("/sessions/" + id).c_str());
        ASSERT_TRUE(read);
        state = parse_json(read)["state"].get<std::string>();
    } while (state == "running" && std::chrono::steady_clock::now() < deadline);
    EXPECT_EQ(state, "stopped");
}

// A settings read of a run that ended by itself, with no session read between, answers 200 with the values the run
// left: the sink counted every sample the source produced.
TEST_F(RealRuntimeHttpApiTest, SettingsReadOfAFiniteRunThatEndedAnswersWithItsFinalValues) {
    gr4cp::test::register_test_blocks();
    constexpr std::uint64_t n_samples = 1000U;
    const auto created = create_session_with_graph(std::format(R"(blocks:
  - id: "gr4cp::test::FiniteSource"
    parameters:
      name: "finite0"
      n_samples: {}
  - id: "gr::blocks::testing::CountingSink<float32>"
    parameters:
      name: "count0"
connections:
  - ["finite0", 0, "count0", 0]
)",
                                                               n_samples));
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "count0"));

    // A run that is stopping has no final values yet, and its read answers 409 until the run has ended.
    int status = 0;
    nlohmann::json body;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        const auto read = client->Get(("/sessions/" + id + "/blocks/count0/settings").c_str());
        ASSERT_TRUE(read);
        status = read->status;
        body = parse_json(read);
    } while (status == 409 && std::chrono::steady_clock::now() < deadline);
    ASSERT_EQ(status, 200) << body.dump();
    EXPECT_EQ(body["settings"]["count"], std::to_string(n_samples)) << body.dump();

    const auto session = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session);
    EXPECT_EQ(parse_json(session)["state"], "stopped");
}

// A 64-bit setting reads as its decimal string while the run lives, here a counting sink's count, and after the run
// has ended, here the least and the greatest value of the two 64-bit types.
TEST_F(RealRuntimeHttpApiTest, SixtyFourBitSettingsReadAsDecimalStringsLiveAndFinal) {
    gr4cp::test::register_test_blocks();
    const auto live = create_session_with_graph(R"(blocks:
  - id: "gr::blocks::basic::SignalGenerator<float32>"
    parameters:
      name: "src0"
      sample_rate: 1000.0
      chunk_size: 32
  - id: "gr::blocks::testing::CountingSink<float32>"
    parameters:
      name: "count0"
connections:
  - ["src0", 0, "count0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + live + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    const auto running = client->Get(("/sessions/" + live + "/blocks/count0/settings").c_str());
    ASSERT_TRUE(running);
    ASSERT_EQ(running->status, 200) << running->body;
    const auto live_settings = parse_json(running)["settings"];
    EXPECT_EQ(live_settings["n_samples_max"], "0") << live_settings.dump();
    ASSERT_TRUE(live_settings["count"].is_string()) << live_settings.dump();
    const auto count = live_settings["count"].get<std::string>();
    EXPECT_EQ(std::to_string(std::stoull(count)), count);
    const auto stopped = client->Post(("/sessions/" + live + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto ended = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::ExtremeValueSource"
    parameters:
      name: "extreme0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["extreme0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto finite = client->Post(("/sessions/" + ended + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(finite);
    ASSERT_EQ(finite->status, 200);
    std::string state;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        const auto read = client->Get(("/sessions/" + ended).c_str());
        ASSERT_TRUE(read);
        state = parse_json(read)["state"].get<std::string>();
    } while (state == "running" && std::chrono::steady_clock::now() < deadline);
    ASSERT_EQ(state, "stopped");

    const auto final_read = client->Get(("/sessions/" + ended + "/blocks/extreme0/settings").c_str());
    ASSERT_TRUE(final_read);
    ASSERT_EQ(final_read->status, 200) << final_read->body;
    const auto final_settings = parse_json(final_read)["settings"];
    EXPECT_EQ(final_settings["lowest"], std::to_string(std::numeric_limits<std::int64_t>::min())) << final_settings.dump();
    EXPECT_EQ(final_settings["highest"], std::to_string(std::numeric_limits<std::uint64_t>::max())) << final_settings.dump();
    EXPECT_EQ(final_settings["n_samples"], 64) << final_settings.dump();
}

// A server over a runtime that loads no plugin: its loader holds the test blocks, and the cases' graphs hold only
// those.
class TestBlockHttpTest : public ::testing::Test {
protected:
    void SetUp() override {
        gr4cp::test::register_test_blocks();
        port = server.bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        server_thread = std::jthread([this] { server.listen_after_bind(); });
        client = std::make_unique<httplib::Client>("127.0.0.1", port);
    }

    void TearDown() override {
        server.stop();
        if (server_thread.joinable()) {
            server_thread.join();
        }
    }

    static nlohmann::json parse_json(const httplib::Result& response) {
        EXPECT_TRUE(response);
        return nlohmann::json::parse(response->body);
    }

    nlohmann::json create_session_with_graph(const std::string& grc) {
        const auto response = client->Post("/sessions",
                                           (R"({"name":"demo","grc":)" + nlohmann::json(grc).dump() + "}").c_str(),
                                           "application/json");
        EXPECT_TRUE(response);
        EXPECT_EQ(response->status, 201);
        return parse_json(response);
    }

    // Returns `text` with the number in each unique name, `<type>#<number>`, written as `N`: core numbers the blocks of
    // a type in the order the process builds them.
    static std::string unique_numbers_masked(const std::string& text) {
        return std::regex_replace(text, std::regex("#[0-9]+"), "#N");
    }

    gr4cp::storage::InMemorySessionRepository repository;
    gr4cp::runtime::Gr4RuntimeManager runtime_manager{std::make_shared<gr::PluginLoader>(
        gr::globalBlockRegistry(), gr::globalSchedulerRegistry(), std::vector<std::string>{})};
    TestBlockCatalogProvider block_catalog_provider;
    TestSchedulerCatalogProvider scheduler_catalog_provider;
    gr4cp::app::SessionService service{repository, runtime_manager};
    gr4cp::app::SessionStreamService session_stream_service;
    gr4cp::app::BlockSettingsService block_settings_service{service, runtime_manager};
    gr4cp::app::BlockCatalogService block_catalog_service{block_catalog_provider};
    gr4cp::app::SchedulerCatalogService scheduler_catalog_service{scheduler_catalog_provider};
    gr4cp::api::HttpServer server{
        service, session_stream_service, block_catalog_service, scheduler_catalog_service, block_settings_service};
    int port = 0;
    std::jthread server_thread;
    std::unique_ptr<httplib::Client> client;
};

// A value outside a setting's range is answered with 400 and the block's refusal, which names the setting and gives
// the range, and the setting keeps its value.
TEST_F(TestBlockHttpTest, ValueOutsideTheRangeIsAnsweredWithTheSettingAndTheBlocksReason) {
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::LimitedSource"
    parameters:
      name: "lim0"
  - id: "gr4cp::test::TerminalSettingsSink"
    parameters:
      name: "sink0"
connections:
  - ["lim0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post("/sessions/" + id + "/start", "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200) << started->body;

    const auto path = "/sessions/" + id + "/blocks/lim0/settings";
    const auto refused = client->Post(path, R"({"gain":2.0})", "application/json");
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused->status, 400) << refused->body;
    EXPECT_EQ(nlohmann::json::parse(refused->body)["error"]["message"],
              "block lim0 refused the settings: gain: out of range [0, 1]: 2")
        << refused->body;

    const auto read = client->Get(path);
    ASSERT_TRUE(read);
    ASSERT_EQ(read->status, 200) << read->body;
    EXPECT_EQ(nlohmann::json::parse(read->body)["settings"]["gain"], 0.5) << read->body;

    const auto stopped = client->Post("/sessions/" + id + "/stop", "", "application/json");
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->status, 200) << stopped->body;
}

// A start or a restart whose graph holds a value core refuses as it builds the graph is answered 409 with the code
// `settings_refused` and each refused entry as core keys it: `<unique name>.<key>`, and the unique name alone for a
// check's refusal that names no setting. The session reads the error. A graph that fails to build with no
// refused entry, here for a type no plugin has, answers 500.
TEST_F(TestBlockHttpTest, ValueRefusedAsTheGraphIsBuiltAnswers409WithEachEntry) {
    const std::vector<std::pair<std::string, std::string>> refusals{
        {R"(blocks:
  - id: "gr4cp::test::LimitedSource"
    parameters:
      name: "lim0"
      gain: 2.0
)",
         "gr4cp::test::LimitedSource#N.gain: out of range [0, 1]: 2"},
        {R"(blocks:
  - id: "gr4cp::test::KeylessRefusalSource"
    parameters:
      name: "keyless0"
      level: 2.0
)",
         "gr4cp::test::KeylessRefusalSource#N: above the source's ceiling"},
    };
    for (const auto& [grc, entries] : refusals) {
        const auto id = create_session_with_graph(grc)["id"].get<std::string>();
        for (const auto* action : {"start", "restart"}) {
            const auto answered = client->Post("/sessions/" + id + "/" + action, "", "application/json");
            ASSERT_TRUE(answered);
            EXPECT_EQ(answered->status, 409) << action << ": " << answered->body;
            const auto error = nlohmann::json::parse(answered->body)["error"];
            EXPECT_EQ(error["code"], "settings_refused") << answered->body;
            EXPECT_EQ(unique_numbers_masked(error["message"].get<std::string>()),
                      std::format("runtime {} failed for session {}: session {} prepare failed: {}",
                                  action, id, id, entries))
                << answered->body;

            const auto read = client->Get("/sessions/" + id);
            ASSERT_TRUE(read);
            ASSERT_EQ(read->status, 200) << read->body;
            const auto session = nlohmann::json::parse(read->body);
            EXPECT_EQ(session["state"], "error") << read->body;
            EXPECT_EQ(session["last_error"], error["message"]) << read->body;
        }
    }

    const auto id =
        create_session_with_graph("blocks:\n  - id: \"gr4cp::test::NoSuchBlock\"\n")["id"].get<std::string>();
    const auto unknown = client->Post("/sessions/" + id + "/start", "", "application/json");
    ASSERT_TRUE(unknown);
    EXPECT_EQ(unknown->status, 500) << unknown->body;
    EXPECT_EQ(nlohmann::json::parse(unknown->body)["error"]["code"], "runtime_error") << unknown->body;
}

// A patch writes back the decimal strings a read returned, then the values one past them, which no double holds. The
// reads return each value exactly. The block reads the string as a decimal integer, ignoring surrounding whitespace and
// a trailing `#` comment. A string it cannot read, or one outside the setting's range, is refused with 400 naming the
// key, and the settings keep their values.
TEST_F(RealRuntimeHttpApiTest, SixtyFourBitSettingsTakeTheDecimalStringsTheyReadAs) {
    gr4cp::test::register_test_blocks();
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::WideIntegerSource"
    parameters:
      name: "wide0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["wide0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    const auto path = "/sessions/" + id + "/blocks/wide0/settings";
    const auto read_settings = [&]() {
        const auto read = client->Get(path.c_str());
        EXPECT_TRUE(read);
        EXPECT_EQ(read ? read->status : 0, 200) << (read ? read->body : "");
        return read ? parse_json(read)["settings"] : nlohmann::json{};
    };
    const auto read_settings_until = [&](const std::string& key, const nlohmann::json& value) {
        auto settings = read_settings();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (settings[key] != value && std::chrono::steady_clock::now() < deadline) {
            settings = read_settings();
        }
        return settings;
    };

    const auto first = read_settings();
    ASSERT_TRUE(first["offset"].is_string()) << first.dump();
    ASSERT_TRUE(first["limit"].is_string()) << first.dump();
    ASSERT_TRUE(first["marks"].is_array() && first["marks"].size() == 2U && first["marks"][0].is_string()) << first.dump();
    const nlohmann::json written_back{{"offset", first["offset"]}, {"limit", first["limit"]}, {"marks", first["marks"]}};
    const auto rewritten = client->Post(path.c_str(), written_back.dump(), "application/json");
    ASSERT_TRUE(rewritten);
    ASSERT_EQ(rewritten->status, 200) << rewritten->body;

    const nlohmann::json next{
        {"offset", std::to_string(std::stoll(first["offset"].get<std::string>()) - 1)},
        {"limit", std::to_string(std::stoull(first["limit"].get<std::string>()) + 1U)},
        {"marks", {std::to_string(std::stoll(first["marks"][0].get<std::string>()) + 1), first["marks"][1]}},
    };
    const auto patched = client->Post(path.c_str(), next.dump(), "application/json");
    ASSERT_TRUE(patched);
    ASSERT_EQ(patched->status, 200) << patched->body;
    const auto settings = read_settings_until("limit", next["limit"]);
    EXPECT_EQ(settings["offset"], next["offset"]) << settings.dump();
    EXPECT_EQ(settings["limit"], next["limit"]) << settings.dump();
    EXPECT_EQ(settings["marks"], next["marks"]) << settings.dump();

    const std::vector<std::pair<std::string, std::string>> refusals{
        {"limit", R"({"limit":"-1"})"},
        {"limit", R"({"limit":"18446744073709551616"})"},
        {"offset", R"({"offset":"12x"})"},
        {"offset", R"({"offset":""})"},
        {"marks", R"({"marks":["1","2.5"]})"},
    };
    for (const auto& [key, patch] : refusals) {
        const auto refused = client->Post(path.c_str(), patch, "application/json");
        ASSERT_TRUE(refused);
        EXPECT_EQ(refused->status, 400) << patch << " " << refused->body;
        EXPECT_NE(refused->body.find(key), std::string::npos) << patch << " " << refused->body;
    }

    // a number still patches a 64-bit setting, and the refused patches staged nothing before it
    const auto numbered = client->Post(path.c_str(), R"({"offset":-5})", "application/json");
    ASSERT_TRUE(numbered);
    ASSERT_EQ(numbered->status, 200) << numbered->body;
    const auto last = read_settings_until("offset", "-5");
    EXPECT_EQ(last["offset"], "-5") << last.dump();
    EXPECT_EQ(last["limit"], next["limit"]) << last.dump();
    EXPECT_EQ(last["marks"], next["marks"]) << last.dump();
}

// A start that core refuses for a block's setting as the graph starts, here a declared default outside the setting's
// bounds that the graph does not replace, is answered 409 with the key as `<unique name>.<key>` and core's reason.
TEST_F(TestBlockHttpTest, StartThatCoreRefusesForASettingAnswers409WithTheKey) {
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::UnboundedDefaultSource"
    parameters:
      name: "unbounded0"
  - id: "gr4cp::test::TerminalSettingsSink"
    parameters:
      name: "sink0"
connections:
  - ["unbounded0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 409) << started->body;
    EXPECT_EQ(parse_json(started)["error"]["code"], "settings_refused") << started->body;
    const auto message = parse_json(started)["error"]["message"];
    ASSERT_TRUE(message.is_string()) << started->body;
    EXPECT_EQ(unique_numbers_masked(message.get<std::string>()),
              std::format("runtime start failed for session {}: session {} start failed: "
                          "gr4cp::test::UnboundedDefaultSource#N.gain: default out of range [0, 1]: 2",
                          id, id))
        << started->body;
}

// Produces zeros until the run stops, and holds `level`. Its start fails a level above 1, as a device limited to 1 would.
struct LevelCappedAtStartSource : gr::Block<LevelCappedAtStartSource> {
    gr::PortOut<float> out;

    struct Settings {
        float level = 0.5F;

        GR_MAKE_REFLECTABLE(Settings, level);
    } settings;

    GR_MAKE_REFLECTABLE(LevelCappedAtStartSource, out, settings);

    explicit LevelCappedAtStartSource(gr::property_map init = {}) : gr::Block<LevelCappedAtStartSource>(std::move(init)) {}

    void start() {
        if (settings.level > 1.0F) {
            this->fail("level", "the device runs a level of 1 at most");
        }
    }

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        std::ranges::fill(outSpan, 0.0F);
        outSpan.publish(outSpan.size());
        return gr::work::Status::OK;
    }
};

// A start or a restart whose block fails a setting in its start hook is answered 409 `settings_refused` with the key as
// `<unique name>.<key>`. No run is left: the session reads `error` with no `execution_id`, and its settings read finds
// no run.
TEST_F(TestBlockHttpTest, SettingFailedAsTheBlockStartsAnswers409AndLeavesNoRun) {
    static const bool registered =
        gr::globalBlockRegistry().insert<LevelCappedAtStartSource>("=gr4cp::test::LevelCappedAtStartSource");
    ASSERT_TRUE(registered);
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::LevelCappedAtStartSource"
    parameters:
      name: "capped0"
      level: 2.0
  - id: "gr4cp::test::TerminalSettingsSink"
    parameters:
      name: "sink0"
connections:
  - ["capped0", 0, "sink0", 0]
)")["id"].get<std::string>();
    for (const auto* action : {"start", "restart"}) {
        const auto answered = client->Post("/sessions/" + id + "/" + action, "", "application/json");
        ASSERT_TRUE(answered);
        ASSERT_EQ(answered->status, 409) << action << ": " << answered->body;
        const auto error = parse_json(answered)["error"];
        EXPECT_EQ(error["code"], "settings_refused") << answered->body;
        EXPECT_NE(unique_numbers_masked(error["message"].get<std::string>())
                      .find("LevelCappedAtStartSource#N.level: "),
                  std::string::npos)
            << answered->body;

        const auto read = client->Get("/sessions/" + id);
        ASSERT_TRUE(read);
        ASSERT_EQ(read->status, 200) << read->body;
        const auto session = parse_json(read);
        EXPECT_EQ(session["state"], "error") << read->body;
        EXPECT_FALSE(session.contains("execution_id")) << read->body;
        const auto settings = client->Get("/sessions/" + id + "/blocks/capped0/settings");
        ASSERT_TRUE(settings);
        EXPECT_EQ(settings->status, 409) << settings->body;
    }
}

// A start that fails for a reason that names no setting, here a block whose start throws, is answered 500. Its text
// gives the thrown reason.
TEST_F(TestBlockHttpTest, StartOfABlockWhoseStartThrowsAnswers500) {
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::DevicelessSource"
    parameters:
      name: "deviceless0"
  - id: "gr4cp::test::TerminalSettingsSink"
    parameters:
      name: "sink0"
connections:
  - ["deviceless0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 500) << started->body;
    EXPECT_EQ(parse_json(started)["error"]["code"], "runtime_error") << started->body;
    const auto text = parse_json(started)["error"]["message"].get<std::string>();
    EXPECT_NE(text.find("the source has no device"), std::string::npos) << text;

    const auto read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(read);
    ASSERT_EQ(read->status, 200) << read->body;
    EXPECT_EQ(parse_json(read)["state"], "error") << read->body;
}

// A start whose graph gives a block a parameter it does not declare is answered 409 with the entry
// `<unique name>.<key>`.
TEST_F(TestBlockHttpTest, UndeclaredParameterOfTheGraphAnswers409WithTheEntry) {
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::LimitedSource"
    parameters:
      name: "lim0"
      gian: 0.5
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 409) << started->body;
    EXPECT_EQ(parse_json(started)["error"]["code"], "settings_refused") << started->body;
    const auto message = parse_json(started)["error"]["message"];
    ASSERT_TRUE(message.is_string()) << started->body;
    EXPECT_EQ(unique_numbers_masked(message.get<std::string>()),
              std::format("runtime start failed for session {}: session {} prepare failed: "
                          "gr4cp::test::LimitedSource#N.gian: unknown setting",
                          id, id))
        << started->body;
}

// A patch takes the two ends of the signed 64-bit range as JSON numbers, alone and in a list, and the reads return each
// exactly. The greatest unsigned 64-bit integer as a number is refused with 400 naming the key, for a signed and an
// unsigned setting and a list of each. A later accepted patch of `offset` applies anything the refused patches staged,
// and the other settings keep their values. The unsigned setting and list then take that value as its decimal string.
TEST_F(RealRuntimeHttpApiTest, SixtyFourBitSettingsTakeNumbersInTheSignedRange) {
    gr4cp::test::register_test_blocks();
    const auto id = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::WideIntegerSource"
    parameters:
      name: "wide0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["wide0", 0, "sink0", 0]
)")["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    const auto path = "/sessions/" + id + "/blocks/wide0/settings";
    const auto read_settings_until = [&](const std::string& key, const nlohmann::json& value) {
        nlohmann::json settings;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        do {
            const auto read = client->Get(path.c_str());
            EXPECT_TRUE(read);
            EXPECT_EQ(read ? read->status : 0, 200) << (read ? read->body : "");
            settings = read ? parse_json(read)["settings"] : nlohmann::json{};
        } while (settings[key] != value && std::chrono::steady_clock::now() < deadline);
        return settings;
    };

    const auto lowest = std::to_string(std::numeric_limits<std::int64_t>::min());
    const auto highest = std::to_string(std::numeric_limits<std::int64_t>::max());
    const auto greatest = std::to_string(std::numeric_limits<std::uint64_t>::max());
    const auto numbered = client->Post(path.c_str(),
                                       R"({"offset":)" + lowest + R"(,"limit":)" + highest + R"(,"marks":[)" + lowest +
                                           "," + highest + R"(],"strides":[)" + highest + "]}",
                                       "application/json");
    ASSERT_TRUE(numbered);
    ASSERT_EQ(numbered->status, 200) << numbered->body;
    const auto settings = read_settings_until("offset", lowest);
    EXPECT_EQ(settings["offset"], lowest) << settings.dump();
    EXPECT_EQ(settings["limit"], highest) << settings.dump();
    EXPECT_EQ(settings["marks"], nlohmann::json::array({lowest, highest})) << settings.dump();
    EXPECT_EQ(settings["strides"], nlohmann::json::array({highest})) << settings.dump();

    for (const auto& [key, patch] : std::vector<std::pair<std::string, std::string>>{
             {"offset", R"({"offset":)" + greatest + "}"},
             {"marks", R"({"marks":[1,)" + greatest + "]}"},
             {"limit", R"({"limit":)" + greatest + "}"},
             {"strides", R"({"strides":[1,)" + greatest + "]}"},
         }) {
        const auto refused = client->Post(path.c_str(), patch, "application/json");
        ASSERT_TRUE(refused);
        EXPECT_EQ(refused->status, 400) << patch << " " << refused->body;
        EXPECT_TRUE(refused->body.find(key) != std::string::npos && refused->body.find(greatest) != std::string::npos)
            << patch << " " << refused->body;
    }

    const auto accepted = client->Post(path.c_str(), R"({"offset":)" + highest + "}", "application/json");
    ASSERT_TRUE(accepted);
    ASSERT_EQ(accepted->status, 200) << accepted->body;
    const auto kept = read_settings_until("offset", highest);
    EXPECT_EQ(kept["offset"], highest) << kept.dump();
    EXPECT_EQ(kept["limit"], highest) << kept.dump();
    EXPECT_EQ(kept["marks"], nlohmann::json::array({lowest, highest})) << kept.dump();
    EXPECT_EQ(kept["strides"], nlohmann::json::array({highest})) << kept.dump();

    const nlohmann::json strings{{"limit", greatest}, {"strides", {greatest}}};
    const auto written = client->Post(path.c_str(), strings.dump(), "application/json");
    ASSERT_TRUE(written);
    ASSERT_EQ(written->status, 200) << written->body;
    const auto last = read_settings_until("limit", greatest);
    EXPECT_EQ(last["limit"], greatest) << last.dump();
    EXPECT_EQ(last["strides"], nlohmann::json::array({greatest})) << last.dump();
    EXPECT_EQ(last["offset"], highest) << last.dump();
    EXPECT_EQ(last["marks"], nlohmann::json::array({lowest, highest})) << last.dump();
}

TEST_F(RealRuntimeHttpApiTest, StopOfARunThatFailedUnreadAnswersWithTheRunsError) {
    gr4cp::test::register_test_blocks();
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::FailingSource"
    parameters:
      name: "failing0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["failing0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "failing0"));

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200) << stopped->body;
    const auto read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(read);
    ASSERT_EQ(read->status, 200) << read->body;

    for (const auto& body : {parse_json(stopped), parse_json(read)}) {
        EXPECT_EQ(body["state"], "error") << body.dump();
        EXPECT_EQ(body["completion_reason"], "error") << body.dump();
        ASSERT_TRUE(body["last_error"].is_string()) << body.dump();
        EXPECT_NE(body["last_error"].get<std::string>().find("the source fails"), std::string::npos) << body.dump();
    }
}

TEST_F(RealRuntimeHttpApiTest, StopOfARunThatFailedAfterAReadAnswersWithTheRunsError) {
    gr4cp::test::register_test_blocks();
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::FailingSource"
    parameters:
      name: "failing0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["failing0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "failing0"));
    const auto first_read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(first_read);
    ASSERT_EQ(parse_json(first_read)["state"], "error") << first_read->body;

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200) << stopped->body;
    const auto read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(read);
    ASSERT_EQ(read->status, 200) << read->body;

    for (const auto& body : {parse_json(stopped), parse_json(read)}) {
        EXPECT_EQ(body["state"], "error") << body.dump();
        EXPECT_EQ(body["completion_reason"], "error") << body.dump();
        EXPECT_EQ(body["last_error"], parse_json(first_read)["last_error"]) << body.dump();
    }
}

TEST_F(RealRuntimeHttpApiTest, StartOfAFiniteRunThatEndedUnreadStartsItAgain) {
    gr4cp::test::register_test_blocks();
    const auto created = create_session_with_graph(R"(blocks:
  - id: "gr4cp::test::FiniteSource"
    parameters:
      name: "finite0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["finite0", 0, "sink0", 0]
)");
    const auto id = created["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);
    ASSERT_TRUE(wait_until_run_is_ending(id, "finite0"));

    // The scheduler has left its running state, and the run ends right after it. A start before that end answers 409.
    int status = 0;
    nlohmann::json body;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        const auto restarted = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
        ASSERT_TRUE(restarted);
        status = restarted->status;
        body = parse_json(restarted);
        if (status == 409) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    } while (status == 409 && std::chrono::steady_clock::now() < deadline);
    EXPECT_EQ(status, 200) << body.dump();
    EXPECT_EQ(body.value("state", std::string()), "running") << body.dump();
}

// Twenty sessions go through create, start, stop and delete over HTTP, each request on whichever server thread takes
// it. The first session starts the thread pools the scheduler and the blocks use, and the baseline is read after it. A
// pool may let an idle worker above its minimum go after its keep-alive, so the count after the sessions may fall below
// the baseline but must not stay above it. The case counts the bytes in live heap allocations, where a deleted session
// that is still held keeps its graph. The twenty sessions together must leave less than the smallest heap one running
// session took. The resident size is printed but not bounded. It counts the freed memory the allocator keeps, and the
// address sanitizer keeps up to 256 MB of freed blocks to catch a use after free.
TEST_F(RealRuntimeHttpApiTest, DeletedSessionsReturnTheirThreadsAndMemory) {
    if (!live_heap_bytes().has_value()) {
        GTEST_SKIP() << "this C library gives no count of live heap bytes";
    }
    const std::string graph = R"(blocks:
  - id: gr::blocks::basic::SignalGenerator<float32>
    parameters:
      name: gen
      sample_rate: !!float32 48000.0
      chunk_size: !!uint32 480
      signal_type: sin
      tone_frequency: !!float32 1000.0
      amplitude: !!float32 1.0
  - id: gr::blocks::math::MultiplyConst<float32>
    parameters:
      name: gain
      value: !!float32 0.5
  - id: gr::blocks::basic::NullSink<float32>
    parameters:
      name: sink
  - id: gr::blocks::testing::CountingSink<float32>
    parameters:
      name: counter
connections:
  - [gen, out, gain, in]
  - [gain, out, sink, in]
  - [gain, out, counter, in]
)";
    std::vector<std::size_t> running_heaps;
    const auto run_session = [this, &graph, &running_heaps] {
        const auto heap_before = *live_heap_bytes();
        const auto id = create_session_with_graph(graph)["id"].get<std::string>();
        const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
        ASSERT_TRUE(started);
        ASSERT_EQ(started->status, 200) << started->body;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto heap_running = *live_heap_bytes();
        running_heaps.push_back(heap_running > heap_before ? heap_running - heap_before : 0U);
        const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
        ASSERT_TRUE(stopped);
        ASSERT_EQ(stopped->status, 200) << stopped->body;
        const auto removed = client->Delete(("/sessions/" + id).c_str());
        ASSERT_TRUE(removed);
        ASSERT_EQ(removed->status, 204) << removed->body;
    };

    run_session();
    const auto baseline = process_status();
    const auto baseline_heap = *live_heap_bytes();
    running_heaps.clear();
    constexpr int kSessions = 20;
    for (int index = 0; index < kSessions; ++index) {
        run_session();
    }

    // a run's threads are joined when its session is deleted; a thread still exiting leaves the count within the
    // fifteen seconds below, longer than the pool's ten second keep-alive for a worker a later session made it add
    auto after = process_status();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (after.threads > baseline.threads && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        after = process_status();
    }
    // Connections or idle pool threads counted in the baseline may have finished too.
    EXPECT_LE(after.threads, baseline.threads) << "a session left a thread running";

    ASSERT_FALSE(running_heaps.empty());
    const auto session_heap = std::ranges::min(running_heaps);
    if (session_heap == 0U) {
        GTEST_SKIP() << "the heap count does not see this allocator";
    }
    const auto after_heap = *live_heap_bytes();
    const auto heap_left = after_heap > baseline_heap ? after_heap - baseline_heap : 0U;
    EXPECT_LT(heap_left, session_heap) << "live heap " << baseline_heap << " bytes before, " << after_heap
                                       << " bytes after " << kSessions << " sessions; one running session took "
                                       << session_heap << " bytes";
    const double growth_per_session = (after.resident_mb - baseline.resident_mb) / kSessions;
    std::printf("live heap %.2f MB before, %.2f MB after %d sessions, %.2f MB for one running session; "
                "resident %.1f MB before, %.1f MB after (%.2f MB per session); threads %d before, %d after\n",
                static_cast<double>(baseline_heap) / 1048576.0,
                static_cast<double>(after_heap) / 1048576.0,
                kSessions,
                static_cast<double>(session_heap) / 1048576.0,
                baseline.resident_mb,
                after.resident_mb,
                growth_per_session,
                baseline.threads,
                after.threads);
}

const std::string kVectorSettingsGraph = R"(blocks:
  - id: "gr4cp::test::VectorSettingsSource"
    parameters:
      name: "vector0"
  - id: "gr::blocks::basic::NullSink<float32>"
    parameters:
      name: "sink0"
connections:
  - ["vector0", 0, "sink0", 0]
)";

TEST_F(RealRuntimeHttpApiTest, VectorAndComplexSettingsReadAsArraysAndParts) {
    gr4cp::test::register_test_blocks();
    const auto id = create_session_with_graph(kVectorSettingsGraph)["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);

    const auto read = client->Get(("/sessions/" + id + "/blocks/vector0/settings").c_str());
    ASSERT_TRUE(read);
    ASSERT_EQ(read->status, 200) << read->body;
    const auto settings = parse_json(read)["settings"];
    EXPECT_EQ(settings["gains"], nlohmann::json::parse("[1.0, 2.0]")) << settings.dump();
    EXPECT_EQ(settings["antennas"], nlohmann::json::parse(R"(["RX", "TX"])")) << settings.dump();
    EXPECT_EQ(settings["correction"], nlohmann::json::parse(R"({"real": 1.0, "imag": -0.5})")) << settings.dump();
    EXPECT_EQ(settings["taps"], nlohmann::json::parse(R"([{"real": 1.0, "imag": 0.0}])")) << settings.dump();

    // the read of the stopped run's final values holds the same keys and values in the same form
    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    const auto final_read = client->Get(("/sessions/" + id + "/blocks/vector0/settings").c_str());
    ASSERT_TRUE(final_read);
    ASSERT_EQ(final_read->status, 200) << final_read->body;
    EXPECT_EQ(parse_json(final_read)["settings"], settings);
}

TEST_F(RealRuntimeHttpApiTest, VectorAndComplexSettingsPatchApplies) {
    gr4cp::test::register_test_blocks();
    const auto id = create_session_with_graph(kVectorSettingsGraph)["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    ASSERT_EQ(started->status, 200);

    const auto patched = client->Post(("/sessions/" + id + "/blocks/vector0/settings").c_str(),
                                      R"({"gains":[0.5, 4, 0.25],"antennas":["A"],"correction":{"real":0.0,"imag":2.0},)"
                                      R"("taps":[{"real":0.5,"imag":-0.5},{"real":0.25,"imag":0}]})",
                                      "application/json");
    ASSERT_TRUE(patched);
    ASSERT_EQ(patched->status, 200) << patched->body;

    // a staged patch applies at the block's next work call
    nlohmann::json settings;
    const auto expected_gains = nlohmann::json::parse("[0.5, 4.0, 0.25]");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    do {
        const auto read = client->Get(("/sessions/" + id + "/blocks/vector0/settings").c_str());
        ASSERT_TRUE(read);
        ASSERT_EQ(read->status, 200) << read->body;
        settings = parse_json(read)["settings"];
    } while (settings["gains"] != expected_gains && std::chrono::steady_clock::now() < deadline);
    EXPECT_EQ(settings["gains"], expected_gains) << settings.dump();
    EXPECT_EQ(settings["antennas"], nlohmann::json::parse(R"(["A"])")) << settings.dump();
    EXPECT_EQ(settings["correction"], nlohmann::json::parse(R"({"real": 0.0, "imag": 2.0})")) << settings.dump();
    EXPECT_EQ(settings["taps"], nlohmann::json::parse(R"([{"real": 0.5, "imag": -0.5}, {"real": 0.25, "imag": 0.0}])"))
        << settings.dump();

    const auto refused = client->Post(("/sessions/" + id + "/blocks/vector0/settings").c_str(),
                                      R"({"gains":[1.0, "loud"]})",
                                      "application/json");
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused->status, 400) << refused->body;
}

TEST_F(HttpApiTest, SequentialRequestsDoNotKeepFinishedConnectionThreads) {
#ifndef __linux__
    GTEST_SKIP() << "reads the virtual size from /proc/self/status";
#else
    // Each request opens its own connection, and the server serves each connection on its own thread. A thread
    // that ends without being joined keeps its stack mapped, and the virtual size grows by one stack per request.
    // Threads that serve their first request also grow it, as the allocator gives them arenas. The warm-up
    // requests, four for each worker of the internal HTTP server, come before the measure.
    const std::size_t warmup_requests = 4U * static_cast<std::size_t>(CPPHTTPLIB_THREAD_POOL_COUNT);
    constexpr std::size_t kMeasuredRequests = 128U;
    const auto stack_size = default_thread_stack_size();
    ASSERT_TRUE(stack_size.has_value());

    const auto send_requests = [this](const std::size_t count) {
        for (std::size_t index = 0U; index < count; ++index) {
            const auto response = client->Get("/healthz");
            if (!response || response->status != 200) {
                return false;
            }
        }
        return true;
    };

    ASSERT_TRUE(send_requests(warmup_requests));
    const auto before = process_virtual_size();
    ASSERT_TRUE(before.has_value());
    ASSERT_TRUE(send_requests(kMeasuredRequests));
    const auto after = process_virtual_size();
    ASSERT_TRUE(after.has_value());

    // A server that keeps its ended threads grows by one stack per request. Arenas and the stack cache stay well below
    // a quarter of that.
    const auto growth = *after > *before ? *after - *before : std::size_t{0U};
    EXPECT_LT(growth, kMeasuredRequests / 4U * *stack_size)
        << "the virtual size grew by " << growth << " bytes over " << kMeasuredRequests << " requests, with a thread stack of "
        << *stack_size << " bytes";
#endif
}

// A stop with no client connected returns in a few tens of milliseconds. The bound is far above that, and a stop that
// waits on a client never returns within it.
constexpr std::chrono::milliseconds kStopBound{2000};

TEST_F(HttpApiTest, StopReturnsWhileAClientSendsNothing) {
    std::vector<tcp::socket> clients;
    clients.push_back(connect_raw_client());

    EXPECT_TRUE(stop_returns_while_clients_stay_open(clients, kStopBound))
        << "stop waited on a connection that sent no request";
}

TEST_F(HttpApiTest, StopReturnsWhileAClientHasSentHalfARequest) {
    const std::string body = R"({"name":"demo","grc":"flowgraph"})";
    const std::string head = "POST /sessions HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: " +
                             std::to_string(body.size()) + "\r\n\r\n";
    std::vector<tcp::socket> clients;
    clients.push_back(connect_raw_client());
    asio::write(clients.back(), asio::buffer(head + body.substr(0, body.size() / 2U)));

    EXPECT_TRUE(stop_returns_while_clients_stay_open(clients, kStopBound))
        << "stop waited on a connection that sent half a request";
}

TEST_F(HttpApiTest, GetBlocksSuccess) {
    const auto response = client->Get("/blocks");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    ASSERT_EQ(body.size(), 5U);
    EXPECT_EQ(body[0]["category"], "Analog");
    EXPECT_EQ(body[0]["name"], "WFM Receive");
    EXPECT_TRUE(body[0]["inputs"].is_array());
    EXPECT_TRUE(body[0]["outputs"].is_array());
    EXPECT_TRUE(body[0]["parameters"].is_array());
}

TEST_F(HttpApiTest, GetBlocksDoesNotAdvertiseContentEncodingForIdentityBody) {
    const httplib::Headers headers{{"Accept-Encoding", "br, gzip, deflate"}};
    const auto response = client->Get("/blocks", headers);

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    EXPECT_FALSE(response->has_header("Content-Encoding"));

    const auto body = parse_json(response);
    ASSERT_EQ(body.size(), 5U);
}

TEST_F(HttpApiTest, GetBlocksUsesDeterministicOrdering) {
    const auto response = client->Get("/blocks");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    ASSERT_EQ(body.size(), 5U);

    for (std::size_t index = 1; index < body.size(); ++index) {
        const auto& previous = body[index - 1];
        const auto& current = body[index];
        const auto previous_category = previous.at("category").get<std::string>();
        const auto current_category = current.at("category").get<std::string>();
        const auto previous_name = previous.at("name").get<std::string>();
        const auto current_name = current.at("name").get<std::string>();
        const auto previous_id = previous.at("id").get<std::string>();
        const auto current_id = current.at("id").get<std::string>();

        const bool in_order = previous_category < current_category ||
                              (previous_category == current_category &&
                               (previous_name < current_name ||
                                (previous_name == current_name && previous_id < current_id)));
        EXPECT_TRUE(in_order);
    }
}

TEST_F(HttpApiTest, GetBlockByIdSuccess) {
    const auto response = client->Get("/blocks/blocks.math.add_ff");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    EXPECT_EQ(body["id"], "blocks.math.add_ff");
    EXPECT_EQ(body["name"], "Add");
    EXPECT_EQ(body["category"], "Math");
    ASSERT_EQ(body["inputs"].size(), 2U);
    ASSERT_EQ(body["parameters"].size(), 1U);
    EXPECT_EQ(body["parameters"][0]["default"], 1.0);
}

TEST_F(HttpApiTest, GetBlockByIdIncludesDynamicCollectionMetadata) {
    const auto response = client->Get("/blocks/blocks.math.add_dynamic");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);

    const auto body = parse_json(response);
    ASSERT_EQ(body["inputs"].size(), 1U);
    const auto& input = body["inputs"][0];
    EXPECT_EQ(input["cardinality_kind"], "dynamic");
    EXPECT_EQ(input["current_port_count"], 3);
    EXPECT_EQ(input["render_port_count"], 3);
    EXPECT_EQ(input["min_port_count"], 1);
    EXPECT_EQ(input["max_port_count"], 32);
    EXPECT_EQ(input["size_parameter"], "n_inputs");
    EXPECT_EQ(input["handle_name_template"], "in#${index}");
}

TEST_F(HttpApiTest, GetBlockByIdIncludesExtendedParameterMetadataWhenAvailable) {
    const auto response = client->Get("/blocks/blocks.math.add_ff");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);

    const auto body = parse_json(response);
    ASSERT_EQ(body["parameters"].size(), 1U);
    const auto& parameter = body["parameters"][0];
    ASSERT_TRUE(parameter.contains("summary"));
    ASSERT_TRUE(parameter.contains("runtime_mutability"));
    ASSERT_TRUE(parameter.contains("value_kind"));
    ASSERT_TRUE(parameter.contains("ui_hint"));
    EXPECT_EQ(parameter["summary"], "Scale factor");
    EXPECT_EQ(parameter["runtime_mutability"], "mutable");
    EXPECT_EQ(parameter["value_kind"], "scalar");
    EXPECT_EQ(parameter["ui_hint"], "advanced");
    EXPECT_FALSE(parameter.contains("enum_labels"));
    EXPECT_FALSE(parameter.contains("enum_source"));
    EXPECT_FALSE(parameter.contains("allow_custom_value"));
}

TEST_F(HttpApiTest, GetBlockByIdOmitsUnknownExtendedParameterMetadata) {
    const auto response = client->Get("/blocks/blocks.sources.signal_source_f");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);

    const auto body = parse_json(response);
    ASSERT_EQ(body["parameters"].size(), 1U);
    const auto& parameter = body["parameters"][0];
    EXPECT_FALSE(parameter.contains("runtime_mutability"));
    EXPECT_FALSE(parameter.contains("value_kind"));
    EXPECT_FALSE(parameter.contains("enum_labels"));
    EXPECT_FALSE(parameter.contains("enum_source"));
    EXPECT_FALSE(parameter.contains("ui_hint"));
    EXPECT_FALSE(parameter.contains("allow_custom_value"));
}

TEST_F(HttpApiTest, GetBlockByEncodedIdSuccess) {
    const auto id = "gr::blocks::math::MathOpImpl<float32, std::plus<float32>>";
    const auto response = client->Get(("/blocks/" + url_encode(id)).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    EXPECT_EQ(body["id"], id);
    ASSERT_EQ(body["inputs"].size(), 1U);
    ASSERT_TRUE(body["inputs"][0].contains("cardinality_kind"));
    ASSERT_TRUE(body["inputs"][0].contains("current_port_count"));
    EXPECT_EQ(body["inputs"][0]["cardinality_kind"], "dynamic");
    EXPECT_EQ(body["inputs"][0]["current_port_count"], 2);
    ASSERT_EQ(body["parameters"].size(), 1U);
}

TEST_F(HttpApiTest, ListedBlockIdsRoundTripIntoDetails) {
    const auto listed = client->Get("/blocks");
    ASSERT_TRUE(listed);
    ASSERT_EQ(listed->status, 200);
    const auto blocks = parse_json(listed);
    ASSERT_FALSE(blocks.empty());

    for (const auto& block : blocks) {
        const auto id = block["id"].get<std::string>();
        const auto detail = client->Get(("/blocks/" + url_encode(id)).c_str());
        ASSERT_TRUE(detail) << id;
        EXPECT_EQ(detail->status, 200) << id;
    }
}

TEST_F(HttpApiTest, GetBlockByIdNotFoundReturns404) {
    const auto response = client->Get("/blocks/blocks.missing");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 404);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["error"]["code"], "not_found");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST_F(HttpApiTest, PostSessionsWithMissingGrcReturnsBadRequest) {
    const auto response = client->Post("/sessions", R"({"name":"demo"})", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 400);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    EXPECT_TRUE(body.contains("error"));
    EXPECT_EQ(body["error"]["code"], "validation_error");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST_F(HttpApiTest, PostSessionsWithMalformedJsonReturnsBadRequest) {
    const auto response = client->Post("/sessions", R"({"name":"demo","grc":)", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 400);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    EXPECT_TRUE(body.contains("error"));
    EXPECT_EQ(body["error"]["code"], "validation_error");
    EXPECT_EQ(body["error"]["message"], "request body must be valid JSON");
}

TEST_F(HttpApiTest, PostSessionsWithoutNameUsesEmptyString) {
    const auto response = client->Post("/sessions", R"({"grc":"flowgraph"})", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 201);
    expect_json_content_type(response);
    EXPECT_EQ(parse_json(response)["name"], "");
}

TEST_F(HttpApiTest, GetSessionsWhenEmpty) {
    const auto response = client->Get("/sessions");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    EXPECT_EQ(parse_json(response), nlohmann::json::array());
}

TEST_F(HttpApiTest, GetSessionsAfterCreate) {
    const auto created = client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json");
    ASSERT_TRUE(created);

    const auto response = client->Get("/sessions");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);

    const auto body = parse_json(response);
    ASSERT_EQ(body.size(), 1U);
    EXPECT_EQ(body[0]["name"], "demo");
    EXPECT_EQ(body[0]["state"], "stopped");
}

TEST_F(HttpApiTest, GetSessionByIdSuccess) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto response = client->Get(("/sessions/" + created["id"].get<std::string>()).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["id"], created["id"]);
    EXPECT_EQ(body["state"], "stopped");
    EXPECT_TRUE(body["last_error"].is_null());
}

TEST_F(HttpApiTest, AuthoredHttpStreamAppearsOnGetSession) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    expect_single_stream_descriptor(
        body, "series0", "series0", "http_poll", "series-window-json-v1", "/sessions/" + id + "/streams/series0/http");
}

TEST_F(HttpApiTest, AuthoredHttpStreamAppearsInSessionsListWithStreamsMetadata) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get("/sessions");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    ASSERT_EQ(body.size(), 1U);
    ASSERT_TRUE(body[0].contains("streams"));
    ASSERT_EQ(body[0]["streams"].size(), 1U);
    EXPECT_EQ(body[0]["streams"][0]["id"], "series0");
    EXPECT_EQ(body[0]["streams"][0]["transport"], "http_poll");
}

TEST_F(HttpApiTest, ListingSkipsSessionRemovedBeforeStreamLookup) {
    create_running_session();
    create_running_session();
    const auto sessions = service.list();
    ASSERT_EQ(sessions.size(), 2U);

    // The first lookup runs after GET has taken its snapshot, before it looks up the second session.
    runtime_manager.on_stream_lookup = [this, id = sessions[1].id] { service.remove(id); };

    const auto response = client->Get("/sessions");
    ASSERT_TRUE(response);
    ASSERT_EQ(response->status, 200);
    const auto body = parse_json(response);
    ASSERT_TRUE(body.is_array());
    ASSERT_EQ(body.size(), 1U);
    EXPECT_EQ(body[0]["id"], sessions[0].id);

    const auto detail = client->Get(("/sessions/" + sessions[1].id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_EQ(detail->status, 404);
}

TEST_F(HttpApiTest, ListingPropagatesStreamLookupFailures) {
    create_running_session();
    runtime_manager.on_stream_lookup = [] { throw std::runtime_error("stream lookup failed"); };

    const auto response = client->Get("/sessions");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_EQ(parse_json(response)["error"]["code"], "runtime_error");
}

TEST_F(HttpApiTest, UnsupportedGraphOmitsStreamsMetadata) {
    const auto created = create_session_with_graph(unmanaged_graph());
    const auto id = created["id"].get<std::string>();

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_FALSE(parse_json(detail).contains("streams"));

    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    ASSERT_EQ(parse_json(listed).size(), 1U);
    EXPECT_FALSE(parse_json(listed)[0].contains("streams"));
}

TEST_F(HttpApiTest, CompatibilityFlattenedStreamMetadataStillLoadsAndDerivesStreams) {
    const auto created = create_session_with_graph(compatibility_flattened_stream_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    ASSERT_TRUE(body.contains("streams"));
    ASSERT_EQ(body["streams"].size(), 1U);
    EXPECT_EQ(body["streams"][0]["id"], "series0");
}

TEST_F(HttpApiTest, StreamDescriptorDerivationIsStableAcrossReads) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto first = parse_json(client->Get(("/sessions/" + id).c_str()));
    const auto second = parse_json(client->Get(("/sessions/" + id).c_str()));

    ASSERT_TRUE(first.contains("streams"));
    ASSERT_TRUE(second.contains("streams"));
    EXPECT_EQ(first["streams"], second["streams"]);
}

TEST_F(HttpApiTest, PartialAuthoredStreamMetadataOmitsStreamsInsteadOfEmittingPartialContract) {
    const auto created = create_session_with_graph(partially_broken_managed_graph());
    const auto id = created["id"].get<std::string>();

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_FALSE(parse_json(response).contains("streams"));
}

TEST_F(HttpApiTest, GraphWithoutStreamMetadataStaysOnLegacyNoStreamsPath) {
    const auto created = create_session_with_graph(graph_without_stream_metadata());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_FALSE(parse_json(detail).contains("streams"));
}

TEST_F(HttpApiTest, UnsupportedAuthoredTransportFailsExplicitlyOnStart) {
    const auto created = create_session_with_graph(unsupported_transport_graph());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 500);
    const auto error = parse_json(started);
    EXPECT_EQ(error["error"]["code"], "runtime_error");
    EXPECT_NE(error["error"]["message"].get<std::string>().find("managed stream transport is not supported"), std::string::npos);

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    const auto body = parse_json(detail);
    EXPECT_EQ(body["state"], "error");
    EXPECT_FALSE(body.contains("streams"));
}

TEST_F(HttpApiTest, AuthoredStreamPlanningDoesNotChangeLifecycleBehavior) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_EQ(parse_json(started)["state"], "running");

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->status, 200);
    EXPECT_EQ(parse_json(stopped)["state"], "stopped");
}

TEST_F(HttpApiTest, AuthoredStreamsAreOmittedUntilSessionIsRunning) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_FALSE(parse_json(response).contains("streams"));
}

TEST_F(HttpApiTest, BrowserFacingHttpRouteProxiesActiveSessionStream) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    runtime_manager.stream_payloads[id + "/series0"] = R"({"samples":[1,2,3]})";
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body, R"({"samples":[1,2,3]})");
    EXPECT_EQ(response->get_header_value("Content-Type"), "application/json");
}

TEST_F(HttpApiTest, AuthoredHttpStreamDescriptorUsesHttpRouteShapeForDifferentPayloadContract) {
    const auto created = create_session_with_graph(alternate_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    expect_single_stream_descriptor(body,
                                    "waterfall0",
                                    "waterfall0",
                                    "http_poll",
                                    "waterfall-spectrum-json-v1",
                                    "/sessions/" + id + "/streams/waterfall0/http");
}

TEST_F(HttpApiTest, AuthoredWebsocketStreamDescriptorUsesWsRouteShape) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    expect_single_stream_descriptor(
        body, "series0", "series0", "websocket", "series-window-json-v1", "/sessions/" + id + "/streams/series0/ws");
}

TEST_F(HttpApiTest, AuthoredWebsocketStreamDescriptorPreservesPayloadFormatAcrossBlockIds) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    expect_single_stream_descriptor(
        body, "spectrum0", "spectrum0", "websocket", "dataset-xy-json-v1", "/sessions/" + id + "/streams/spectrum0/ws");
}

TEST_F(HttpApiTest, AuthoredWebsocketStreamDescriptorSupportsAlternatePayloadContracts) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    expect_single_stream_descriptor(body,
                                    "waterfall0",
                                    "waterfall0",
                                    "websocket",
                                    "waterfall-spectrum-json-v1",
                                    "/sessions/" + id + "/streams/waterfall0/ws");
}

TEST_F(HttpApiTest, BrowserFacingHttpRouteProxiesAlternatePayloadContractVerbatim) {
    const auto created = create_session_with_graph(alternate_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    runtime_manager.stream_payloads[id + "/waterfall0"] =
        R"({"payload_format":"waterfall-spectrum-json-v1","layout":"waterfall_matrix","rows":1,"cols":2,"data":[[1.0,2.0]]})";
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Get(("/sessions/" + id + "/streams/waterfall0/http").c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_EQ(response->body,
              R"({"payload_format":"waterfall-spectrum-json-v1","layout":"waterfall_matrix","rows":1,"cols":2,"data":[[1.0,2.0]]})");
    EXPECT_EQ(response->get_header_value("Content-Type"), "application/json");
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteUpgradesAndProxiesFrames) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));

    runtime_manager.send_websocket_text(id, "series0", R"({"samples":[1,2,3]})");

    EXPECT_EQ(read_websocket_text(stream), R"({"samples":[1,2,3]})");
    ASSERT_TRUE(runtime_manager.internal_port_for(id, "series0").has_value());
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteForwardsLargeSnapshotAndSubsequentDelta) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    stream.read_message_max(128ULL * 1024 * 1024);
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));
    const std::string snapshot(24 * 1024 * 1024, 's');
    runtime_manager.send_websocket_text(id, "series0", snapshot);
    EXPECT_EQ(read_websocket_text(stream), snapshot);
    runtime_manager.send_websocket_text(id, "series0", R"({"cursor":"9007199254740993"})");
    EXPECT_EQ(read_websocket_text(stream), R"({"cursor":"9007199254740993"})");
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json"));
    EXPECT_TRUE(wait_for_websocket_close(stream));
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteSurvivesQuietNonReadingSource) {
    expect_websocket_survives_quiet_source(false);
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteSurvivesQuietReadingSource) {
    expect_websocket_survives_quiet_source(true);
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteProxiesAlternatePayloadFramesVerbatim) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/spectrum0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "spectrum0"));

    runtime_manager.send_websocket_text(id, "spectrum0", R"({"bins":[[0.1,-42.0],[0.2,-41.5]]})");

    EXPECT_EQ(read_websocket_text(stream), R"({"bins":[[0.1,-42.0],[0.2,-41.5]]})");
    ASSERT_TRUE(runtime_manager.internal_port_for(id, "spectrum0").has_value());
}

TEST_F(HttpApiTest, BrowserFacingWebsocketRouteAlsoProxiesMatrixPayloadFramesVerbatim) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    auto stream = connect_websocket("/sessions/" + id + "/streams/waterfall0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "waterfall0"));

    runtime_manager.send_websocket_text(
        id,
        "waterfall0",
        R"({"payload_format":"waterfall-spectrum-json-v1","layout":"waterfall_matrix","rows":1,"cols":2,"data":[[1.0,2.0]]})");

    EXPECT_EQ(read_websocket_text(stream),
              R"({"payload_format":"waterfall-spectrum-json-v1","layout":"waterfall_matrix","rows":1,"cols":2,"data":[[1.0,2.0]]})");
    ASSERT_TRUE(runtime_manager.internal_port_for(id, "waterfall0").has_value());
}

TEST_F(HttpApiTest, TwoAuthoredHttpStreamSessionsRunConcurrentlyWithDistinctBindingsAndRoutes) {
    const auto first = create_session_with_graph(authored_http_poll_graph());
    const auto second = create_session_with_graph(authored_http_poll_graph());
    const auto first_id = first["id"].get<std::string>();
    const auto second_id = second["id"].get<std::string>();
    runtime_manager.stream_payloads[first_id + "/series0"] = R"({"session":"first"})";
    runtime_manager.stream_payloads[second_id + "/series0"] = R"({"session":"second"})";

    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json"));

    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "series0").has_value());
    ASSERT_TRUE(runtime_manager.internal_port_for(second_id, "series0").has_value());
    EXPECT_NE(*runtime_manager.internal_port_for(first_id, "series0"),
              *runtime_manager.internal_port_for(second_id, "series0"));

    const auto first_route = client->Get(("/sessions/" + first_id + "/streams/series0/http").c_str());
    const auto second_route = client->Get(("/sessions/" + second_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(first_route);
    ASSERT_TRUE(second_route);
    EXPECT_EQ(first_route->body, R"({"session":"first"})");
    EXPECT_EQ(second_route->body, R"({"session":"second"})");
}

TEST_F(HttpApiTest, StoppingAuthoredHttpStreamSessionRemovesBrowserStreamAvailability) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto before_stop = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(before_stop);
    EXPECT_EQ(before_stop->status, 200);

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto after_stop = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(after_stop);
    EXPECT_EQ(after_stop->status, 409);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(id));
}

TEST_F(HttpApiTest, StoppingAlternateHttpPayloadSessionRemovesBrowserStreamAvailability) {
    const auto created = create_session_with_graph(alternate_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto before_stop = client->Get(("/sessions/" + id + "/streams/waterfall0/http").c_str());
    ASSERT_TRUE(before_stop);
    EXPECT_EQ(before_stop->status, 200);

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto after_stop = client->Get(("/sessions/" + id + "/streams/waterfall0/http").c_str());
    ASSERT_TRUE(after_stop);
    EXPECT_EQ(after_stop->status, 409);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(id));
}

TEST_F(HttpApiTest, StoppingMatrixWebsocketStreamSessionRemovesBrowserStreamAvailability) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto before_stop = client->Get(("/sessions/" + id + "/streams/waterfall0/ws").c_str());
    ASSERT_TRUE(before_stop);
    EXPECT_EQ(before_stop->status, 426);

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto after_stop = client->Get(("/sessions/" + id + "/streams/waterfall0/ws").c_str());
    ASSERT_TRUE(after_stop);
    EXPECT_EQ(after_stop->status, 409);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(id));
}

TEST_F(HttpApiTest, StoppingAuthoredWebsocketStreamSessionRemovesBrowserStreamAvailability) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto before_stop = client->Get(("/sessions/" + id + "/streams/series0/ws").c_str());
    ASSERT_TRUE(before_stop);
    EXPECT_EQ(before_stop->status, 426);

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);

    const auto after_stop = client->Get(("/sessions/" + id + "/streams/series0/ws").c_str());
    ASSERT_TRUE(after_stop);
    EXPECT_EQ(after_stop->status, 409);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(id));
}

TEST_F(HttpApiTest, NonRunningAuthoredWebsocketStreamOmitsStreamsAndRejectsWebsocketRoute) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_FALSE(parse_json(detail).contains("streams"));

    const auto route = client->Get(("/sessions/" + id + "/streams/spectrum0/ws").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 409);
    EXPECT_EQ(parse_json(route)["error"]["code"], "invalid_state");
}

TEST_F(HttpApiTest, RestartInvalidatesOldWebsocketBindingAndNewRouteUsesNewGeneration) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "series0");
    ASSERT_TRUE(first_port.has_value());

    auto old_stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));
    runtime_manager.send_websocket_text(id, "series0", "generation-1");
    EXPECT_EQ(read_websocket_text(old_stream), "generation-1");

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    ASSERT_EQ(restarted->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(old_stream));

    const auto second_port = runtime_manager.internal_port_for(id, "series0");
    ASSERT_TRUE(second_port.has_value());
    EXPECT_NE(*first_port, *second_port);

    auto new_stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));
    runtime_manager.send_websocket_text(id, "series0", "generation-2");
    EXPECT_EQ(read_websocket_text(new_stream), "generation-2");
}

TEST_F(HttpApiTest, RestartInvalidatesOldAlternateWebsocketBindingAndNewRouteUsesNewGeneration) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "spectrum0");
    ASSERT_TRUE(first_port.has_value());

    auto old_stream = connect_websocket("/sessions/" + id + "/streams/spectrum0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "spectrum0"));
    runtime_manager.send_websocket_text(id, "spectrum0", "generation-1");
    EXPECT_EQ(read_websocket_text(old_stream), "generation-1");

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    ASSERT_EQ(restarted->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(old_stream));

    const auto second_port = runtime_manager.internal_port_for(id, "spectrum0");
    ASSERT_TRUE(second_port.has_value());
    EXPECT_NE(*first_port, *second_port);

    auto new_stream = connect_websocket("/sessions/" + id + "/streams/spectrum0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "spectrum0"));
    runtime_manager.send_websocket_text(id, "spectrum0", "generation-2");
    EXPECT_EQ(read_websocket_text(new_stream), "generation-2");
}

TEST_F(HttpApiTest, RestartInvalidatesOldMatrixWebsocketBindingAndNewRouteUsesNewGeneration) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "waterfall0");
    ASSERT_TRUE(first_port.has_value());

    auto old_stream = connect_websocket("/sessions/" + id + "/streams/waterfall0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "waterfall0"));
    runtime_manager.send_websocket_text(id, "waterfall0", "generation-1");
    EXPECT_EQ(read_websocket_text(old_stream), "generation-1");

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    ASSERT_EQ(restarted->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(old_stream));

    const auto second_port = runtime_manager.internal_port_for(id, "waterfall0");
    ASSERT_TRUE(second_port.has_value());
    EXPECT_NE(*first_port, *second_port);

    auto new_stream = connect_websocket("/sessions/" + id + "/streams/waterfall0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "waterfall0"));
    runtime_manager.send_websocket_text(id, "waterfall0", "generation-2");
    EXPECT_EQ(read_websocket_text(new_stream), "generation-2");
}

TEST_F(HttpApiTest, StopClosesExistingWebsocketConnectionsDeterministically) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    auto stream = connect_websocket("/sessions/" + id + "/streams/series0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "series0"));

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(stream));
}

TEST_F(HttpApiTest, StopClosesExistingAlternateWebsocketConnectionsDeterministically) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    auto stream = connect_websocket("/sessions/" + id + "/streams/spectrum0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "spectrum0"));

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(stream));
}

TEST_F(HttpApiTest, StopClosesExistingMatrixWebsocketConnectionsDeterministically) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    auto stream = connect_websocket("/sessions/" + id + "/streams/waterfall0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(id, "waterfall0"));

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_TRUE(wait_for_websocket_close(stream));
}

TEST_F(HttpApiTest, RestartKeepsBrowserRouteShapeAndAllocatesFreshBinding) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "series0");
    ASSERT_TRUE(first_port.has_value());

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    EXPECT_EQ(restarted->status, 200);

    const auto body = parse_json(client->Get(("/sessions/" + id).c_str()));
    ASSERT_TRUE(body.contains("streams"));
    ASSERT_EQ(body["streams"].size(), 1U);
    EXPECT_EQ(body["streams"][0]["path"], "/sessions/" + id + "/streams/series0/http");
    ASSERT_TRUE(runtime_manager.internal_port_for(id, "series0").has_value());
    EXPECT_TRUE(runtime_manager.has_stream_bindings(id));
}

TEST_F(HttpApiTest, RestartMatrixWebsocketRouteKeepsBrowserRouteShapeAndAllocatesFreshBinding) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "waterfall0");
    ASSERT_TRUE(first_port.has_value());

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    EXPECT_EQ(restarted->status, 200);

    const auto body = parse_json(client->Get(("/sessions/" + id).c_str()));
    ASSERT_TRUE(body.contains("streams"));
    ASSERT_EQ(body["streams"].size(), 1U);
    EXPECT_EQ(body["streams"][0]["path"], "/sessions/" + id + "/streams/waterfall0/ws");
    const auto second_port = runtime_manager.internal_port_for(id, "waterfall0");
    ASSERT_TRUE(second_port.has_value());
    EXPECT_NE(*first_port, *second_port);
}

TEST_F(HttpApiTest, RestartWebsocketRouteKeepsBrowserRouteShapeAndAllocatesFreshBinding) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    const auto first_port = runtime_manager.internal_port_for(id, "series0");
    ASSERT_TRUE(first_port.has_value());

    const auto restarted = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    EXPECT_EQ(restarted->status, 200);

    const auto body = parse_json(client->Get(("/sessions/" + id).c_str()));
    ASSERT_TRUE(body.contains("streams"));
    ASSERT_EQ(body["streams"].size(), 1U);
    EXPECT_EQ(body["streams"][0]["path"], "/sessions/" + id + "/streams/series0/ws");
    const auto second_port = runtime_manager.internal_port_for(id, "series0");
    ASSERT_TRUE(second_port.has_value());
    EXPECT_NE(*first_port, *second_port);
}

TEST_F(HttpApiTest, StopFailureLeavesHttpStreamBindingsUnreleasedAndSessionErrorIsExplicit) {
    const auto created = create_session_with_graph(authored_http_poll_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    runtime_manager.stop_exception =
        std::make_exception_ptr(std::runtime_error("teardown timed out after 2000 ms"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_TRUE(runtime_manager.has_stream_bindings(id));
    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    EXPECT_EQ(parse_json(session_response)["state"], "error");
}

TEST_F(HttpApiTest, StopFailureLeavesWebsocketStreamBindingsUnreleasedAndSessionErrorIsExplicit) {
    const auto created = create_session_with_graph(authored_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    runtime_manager.stop_exception =
        std::make_exception_ptr(std::runtime_error("teardown timed out after 2000 ms"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_TRUE(runtime_manager.has_stream_bindings(id));
    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    EXPECT_EQ(parse_json(session_response)["state"], "error");
}

TEST_F(HttpApiTest, StopFailureLeavesAlternateWebsocketBindingsUnreleasedAndSessionErrorIsExplicit) {
    const auto created = create_session_with_graph(alternate_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    runtime_manager.stop_exception =
        std::make_exception_ptr(std::runtime_error("teardown timed out after 2000 ms"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_TRUE(runtime_manager.has_stream_bindings(id));
    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    EXPECT_EQ(parse_json(session_response)["state"], "error");
}

TEST_F(HttpApiTest, StopFailureLeavesMatrixWebsocketBindingsUnreleasedAndSessionErrorIsExplicit) {
    const auto created = create_session_with_graph(matrix_websocket_graph());
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));
    runtime_manager.stop_exception =
        std::make_exception_ptr(std::runtime_error("teardown timed out after 2000 ms"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_TRUE(runtime_manager.has_stream_bindings(id));
    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    EXPECT_EQ(parse_json(session_response)["state"], "error");
}

TEST_F(HttpApiTest, HttpBindingReleasedBeforeStartingNextGraphWithSameAuthoredContract) {
    const auto first = create_session_with_graph(authored_http_poll_graph());
    const auto first_id = first["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "series0").has_value());

    const auto stopped = client->Post(("/sessions/" + first_id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(first_id));

    const auto second = create_session_with_graph(authored_http_poll_graph());
    const auto second_id = second["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_TRUE(runtime_manager.internal_port_for(second_id, "series0").has_value());
    const auto route = client->Get(("/sessions/" + second_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 200);
}

TEST_F(HttpApiTest, AlternateHttpBindingReleasedBeforeStartingNextGraphWithSameAuthoredContract) {
    const auto first = create_session_with_graph(alternate_http_poll_graph());
    const auto first_id = first["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "waterfall0").has_value());

    const auto stopped = client->Post(("/sessions/" + first_id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(first_id));

    const auto second = create_session_with_graph(alternate_http_poll_graph());
    const auto second_id = second["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_TRUE(runtime_manager.internal_port_for(second_id, "waterfall0").has_value());
    const auto route = client->Get(("/sessions/" + second_id + "/streams/waterfall0/http").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 200);
}

TEST_F(HttpApiTest, MatrixWebsocketBindingReleasedBeforeStartingNextGraphWithSameAuthoredContract) {
    const auto first = create_session_with_graph(matrix_websocket_graph());
    const auto first_id = first["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "waterfall0").has_value());

    const auto stopped = client->Post(("/sessions/" + first_id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(first_id));

    const auto second = create_session_with_graph(matrix_websocket_graph());
    const auto second_id = second["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_TRUE(runtime_manager.internal_port_for(second_id, "waterfall0").has_value());
    auto route = connect_websocket("/sessions/" + second_id + "/streams/waterfall0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(second_id, "waterfall0"));
    beast::error_code error;
    route.close(websocket::close_code::normal, error);
    EXPECT_FALSE(error);
}

TEST_F(HttpApiTest, WebsocketBindingReleasedBeforeStartingNextGraphWithSameAuthoredContract) {
    const auto first = create_session_with_graph(authored_websocket_graph());
    const auto first_id = first["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "series0").has_value());

    const auto stopped = client->Post(("/sessions/" + first_id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(first_id));

    const auto second = create_session_with_graph(authored_websocket_graph());
    const auto second_id = second["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_TRUE(runtime_manager.internal_port_for(second_id, "series0").has_value());
    const auto route = client->Get(("/sessions/" + second_id + "/streams/series0/ws").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 426);
}

TEST_F(HttpApiTest, AlternateWebsocketBindingReleasedBeforeStartingNextGraphWithSameAuthoredContract) {
    const auto first = create_session_with_graph(alternate_websocket_graph());
    const auto first_id = first["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + first_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(runtime_manager.internal_port_for(first_id, "spectrum0").has_value());

    const auto stopped = client->Post(("/sessions/" + first_id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    ASSERT_EQ(stopped->status, 200);
    EXPECT_FALSE(runtime_manager.has_stream_bindings(first_id));

    const auto second = create_session_with_graph(alternate_websocket_graph());
    const auto second_id = second["id"].get<std::string>();
    const auto started = client->Post(("/sessions/" + second_id + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);
    EXPECT_TRUE(runtime_manager.internal_port_for(second_id, "spectrum0").has_value());
    auto route = connect_websocket("/sessions/" + second_id + "/streams/spectrum0/ws");
    ASSERT_TRUE(runtime_manager.wait_for_websocket_connection(second_id, "spectrum0"));
    beast::error_code error;
    route.close(websocket::close_code::normal, error);
    EXPECT_FALSE(error);
}

TEST_F(HttpApiTest, RunningUnsupportedGraphKeepsLegacyNoStreamBehavior) {
    const auto created = create_session_with_graph(unmanaged_graph());
    const auto id = created["id"].get<std::string>();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    EXPECT_EQ(started->status, 200);

    const auto detail = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_FALSE(parse_json(detail).contains("streams"));
    const auto route = client->Get(("/sessions/" + id + "/streams/series0/http").c_str());
    ASSERT_TRUE(route);
    EXPECT_EQ(route->status, 500);
}

TEST_F(HttpApiTest, GetSessionByIdNotFoundReturns404) {
    const auto response = client->Get("/sessions/sess_missing");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 404);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["error"]["code"], "not_found");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST_F(HttpApiTest, StartSessionSuccess) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto response = client->Post(("/sessions/" + created["id"].get<std::string>() + "/start").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["state"], "running");
    EXPECT_TRUE(body["last_error"].is_null());
}

TEST_F(HttpApiTest, StartSessionWhenAlreadyRunningReturnsConflict) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto path = "/sessions/" + created["id"].get<std::string>() + "/start";
    const auto first = client->Post(path.c_str(), "", "application/json");
    ASSERT_TRUE(first);

    const auto response = client->Post(path.c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 409);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["error"]["code"], "invalid_state");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST_F(HttpApiTest, StopSessionSuccess) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto id = created["id"].get<std::string>();
    ASSERT_TRUE(client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["state"], "stopped");
    EXPECT_TRUE(body["last_error"].is_null());
}

// A session that has not run carries no completion_reason. A stop sets it to stopped, and the next start clears it.
TEST_F(HttpApiTest, CompletionReasonAppearsOnceARunHasEnded) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto id = created["id"].get<std::string>();
    EXPECT_FALSE(created.contains("execution_id"));
    EXPECT_FALSE(created.contains("completion_reason")) << created.dump();

    const auto started = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(started);
    const auto execution_id = parse_json(started).at("execution_id").get<std::string>();
    EXPECT_FALSE(execution_id.empty());
    EXPECT_FALSE(parse_json(started).contains("completion_reason")) << started->body;

    const auto stopped = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");
    ASSERT_TRUE(stopped);
    EXPECT_EQ(parse_json(stopped)["execution_id"], execution_id);
    EXPECT_EQ(parse_json(stopped)["completion_reason"], "stopped") << stopped->body;
    const auto read = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(read);
    EXPECT_EQ(parse_json(read)["execution_id"], execution_id);
    EXPECT_EQ(parse_json(read)["completion_reason"], "stopped") << read->body;
    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    EXPECT_EQ(parse_json(listed)[0]["execution_id"], execution_id);
    EXPECT_EQ(parse_json(listed)[0]["completion_reason"], "stopped") << listed->body;

    const auto restarted = client->Post(("/sessions/" + id + "/start").c_str(), "", "application/json");
    ASSERT_TRUE(restarted);
    EXPECT_NE(parse_json(restarted)["execution_id"], execution_id);
    EXPECT_FALSE(parse_json(restarted).contains("completion_reason")) << restarted->body;
}

TEST_F(HttpApiTest, StopSessionFromStoppedIsNoOpSuccess) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto response = client->Post(("/sessions/" + created["id"].get<std::string>() + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["state"], "stopped");
    EXPECT_TRUE(body["last_error"].is_null());
}

TEST_F(HttpApiTest, GetSessionsRemainsResponsiveDuringSlowStop) {
    const auto id = create_running_session();
    runtime_manager.block_stop_for(id);

    auto stop_future = std::async(std::launch::async, [this, id]() {
        return post_with_fresh_client("/sessions/" + id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(id));

    const auto started = std::chrono::steady_clock::now();
    const auto response = client->Get("/sessions");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_LT(elapsed, std::chrono::milliseconds(300));

    runtime_manager.release_stop_for(id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, SlowAlternateHttpStopDoesNotBlockUnrelatedReadsOrAuthoredHttpOperations) {
    const auto waterfall_created = create_session_with_graph(alternate_http_poll_graph());
    const auto http_created = create_session_with_graph(authored_http_poll_graph());
    const auto waterfall_id = waterfall_created["id"].get<std::string>();
    const auto http_id = http_created["id"].get<std::string>();
    runtime_manager.stream_payloads[http_id + "/series0"] = R"({"session":"http"})";

    ASSERT_TRUE(client->Post(("/sessions/" + waterfall_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(client->Post(("/sessions/" + http_id + "/start").c_str(), "", "application/json"));

    runtime_manager.block_stop_for(waterfall_id);
    auto stop_future = std::async(std::launch::async, [this, waterfall_id]() {
        return post_with_fresh_client("/sessions/" + waterfall_id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(waterfall_id));

    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);

    const auto detail = client->Get(("/sessions/" + http_id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_EQ(detail->status, 200);

    const auto http_route = client->Get(("/sessions/" + http_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(http_route);
    EXPECT_EQ(http_route->status, 200);
    EXPECT_EQ(http_route->body, R"({"session":"http"})");

    runtime_manager.release_stop_for(waterfall_id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, SlowWebsocketStopDoesNotBlockUnrelatedReadsOrAuthoredHttpOperations) {
    const auto ws_created = create_session_with_graph(authored_websocket_graph());
    const auto http_created = create_session_with_graph(authored_http_poll_graph());
    const auto ws_id = ws_created["id"].get<std::string>();
    const auto http_id = http_created["id"].get<std::string>();
    runtime_manager.stream_payloads[http_id + "/series0"] = R"({"session":"http"})";

    ASSERT_TRUE(client->Post(("/sessions/" + ws_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(client->Post(("/sessions/" + http_id + "/start").c_str(), "", "application/json"));

    runtime_manager.block_stop_for(ws_id);
    auto stop_future = std::async(std::launch::async, [this, ws_id]() {
        return post_with_fresh_client("/sessions/" + ws_id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(ws_id));

    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);

    const auto detail = client->Get(("/sessions/" + http_id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_EQ(detail->status, 200);

    const auto http_route = client->Get(("/sessions/" + http_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(http_route);
    EXPECT_EQ(http_route->status, 200);
    EXPECT_EQ(http_route->body, R"({"session":"http"})");

    runtime_manager.release_stop_for(ws_id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, SlowAlternateWebsocketStopDoesNotBlockUnrelatedReadsOrAuthoredHttpOperations) {
    const auto ws_created = create_session_with_graph(alternate_websocket_graph());
    const auto http_created = create_session_with_graph(authored_http_poll_graph());
    const auto ws_id = ws_created["id"].get<std::string>();
    const auto http_id = http_created["id"].get<std::string>();
    runtime_manager.stream_payloads[http_id + "/series0"] = R"({"session":"http"})";

    ASSERT_TRUE(client->Post(("/sessions/" + ws_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(client->Post(("/sessions/" + http_id + "/start").c_str(), "", "application/json"));

    runtime_manager.block_stop_for(ws_id);
    auto stop_future = std::async(std::launch::async, [this, ws_id]() {
        return post_with_fresh_client("/sessions/" + ws_id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(ws_id));

    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);

    const auto detail = client->Get(("/sessions/" + http_id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_EQ(detail->status, 200);

    const auto http_route = client->Get(("/sessions/" + http_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(http_route);
    EXPECT_EQ(http_route->status, 200);
    EXPECT_EQ(http_route->body, R"({"session":"http"})");

    runtime_manager.release_stop_for(ws_id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, SlowMatrixWebsocketStopDoesNotBlockUnrelatedReadsOrAuthoredHttpOperations) {
    const auto waterfall_created = create_session_with_graph(matrix_websocket_graph());
    const auto http_created = create_session_with_graph(authored_http_poll_graph());
    const auto waterfall_id = waterfall_created["id"].get<std::string>();
    const auto http_id = http_created["id"].get<std::string>();
    runtime_manager.stream_payloads[http_id + "/series0"] = R"({"session":"http"})";

    ASSERT_TRUE(client->Post(("/sessions/" + waterfall_id + "/start").c_str(), "", "application/json"));
    ASSERT_TRUE(client->Post(("/sessions/" + http_id + "/start").c_str(), "", "application/json"));

    runtime_manager.block_stop_for(waterfall_id);
    auto stop_future = std::async(std::launch::async, [this, waterfall_id]() {
        return post_with_fresh_client("/sessions/" + waterfall_id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(waterfall_id));

    const auto listed = client->Get("/sessions");
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);

    const auto detail = client->Get(("/sessions/" + http_id).c_str());
    ASSERT_TRUE(detail);
    EXPECT_EQ(detail->status, 200);

    const auto http_route = client->Get(("/sessions/" + http_id + "/streams/series0/http").c_str());
    ASSERT_TRUE(http_route);
    EXPECT_EQ(http_route->status, 200);
    EXPECT_EQ(http_route->body, R"({"session":"http"})");

    runtime_manager.release_stop_for(waterfall_id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, GetSessionByIdRemainsResponsiveDuringSlowStop) {
    const auto id = create_running_session();
    runtime_manager.block_stop_for(id);

    auto stop_future = std::async(std::launch::async, [this, id]() {
        return post_with_fresh_client("/sessions/" + id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(id));

    const auto started = std::chrono::steady_clock::now();
    const auto response = client->Get(("/sessions/" + id).c_str());
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    EXPECT_LT(elapsed, std::chrono::milliseconds(300));

    runtime_manager.release_stop_for(id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, RestartDuringSlowStopIsRejectedDeterministically) {
    const auto id = create_running_session();
    runtime_manager.block_stop_for(id);

    auto stop_future = std::async(std::launch::async, [this, id]() {
        return post_with_fresh_client("/sessions/" + id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(id));

    const auto response = client->Post(("/sessions/" + id + "/restart").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 409);
    EXPECT_EQ(parse_json(response)["error"]["code"], "invalid_state");

    runtime_manager.release_stop_for(id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, RemoveDuringSlowStopDoesNotDeleteSessionPrematurely) {
    const auto id = create_running_session();
    runtime_manager.block_stop_for(id);

    auto stop_future = std::async(std::launch::async, [this, id]() {
        return post_with_fresh_client("/sessions/" + id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(id));

    const auto remove_response = client->Delete(("/sessions/" + id).c_str());

    ASSERT_TRUE(remove_response);
    EXPECT_EQ(remove_response->status, 409);
    EXPECT_EQ(parse_json(remove_response)["error"]["code"], "invalid_state");

    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    EXPECT_EQ(session_response->status, 200);

    runtime_manager.release_stop_for(id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, StopFailureMarksSessionAsError) {
    const auto id = create_running_session();
    runtime_manager.stop_exception =
        std::make_exception_ptr(std::runtime_error("teardown timed out after 2000 ms"));

    const auto response = client->Post(("/sessions/" + id + "/stop").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_EQ(parse_json(response)["error"]["code"], "runtime_error");

    const auto session_response = client->Get(("/sessions/" + id).c_str());
    ASSERT_TRUE(session_response);
    const auto body = parse_json(session_response);
    EXPECT_EQ(body["state"], "error");
    ASSERT_FALSE(body["last_error"].is_null());
    EXPECT_NE(body["last_error"].get<std::string>().find("teardown timed out"), std::string::npos);
}

TEST_F(HttpApiTest, SlowStopDoesNotBlockAnotherSessionsLifecycleOperation) {
    const auto slow_id = create_running_session();
    const auto other_created = create_session_via_api();
    const auto other_id = other_created["id"].get<std::string>();
    runtime_manager.block_stop_for(slow_id);

    auto stop_future = std::async(std::launch::async, [this, slow_id]() {
        return post_with_fresh_client("/sessions/" + slow_id + "/stop");
    });
    ASSERT_TRUE(runtime_manager.wait_for_stop_entry(slow_id));

    const auto started = std::chrono::steady_clock::now();
    const auto start_response = client->Post(("/sessions/" + other_id + "/start").c_str(), "", "application/json");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    ASSERT_TRUE(start_response);
    EXPECT_EQ(start_response->status, 200);
    EXPECT_LT(elapsed, std::chrono::milliseconds(300));

    runtime_manager.release_stop_for(slow_id);
    const auto stop_response = stop_future.get();
    ASSERT_TRUE(stop_response);
    EXPECT_EQ(stop_response->status, 200);
}

TEST_F(HttpApiTest, RestartSessionSuccess) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto response =
        client->Post(("/sessions/" + created["id"].get<std::string>() + "/restart").c_str(), "", "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["state"], "running");
    EXPECT_TRUE(body["last_error"].is_null());
}

TEST_F(HttpApiTest, DeleteSessionSuccessReturnsNoContent) {
    const auto created = parse_json(client->Post("/sessions", R"({"name":"demo","grc":"flowgraph"})", "application/json"));
    const auto response = client->Delete(("/sessions/" + created["id"].get<std::string>()).c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 204);
    EXPECT_TRUE(response->body.empty());

    const auto missing = client->Get(("/sessions/" + created["id"].get<std::string>()).c_str());
    ASSERT_TRUE(missing);
    EXPECT_EQ(missing->status, 404);
    expect_json_content_type(missing);
}

TEST_F(HttpApiTest, DeleteSessionNotFoundReturns404) {
    const auto response = client->Delete("/sessions/sess_missing");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 404);
    expect_json_content_type(response);
    const auto body = parse_json(response);
    EXPECT_EQ(body["error"]["code"], "not_found");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST_F(HttpApiTest, PostBlockSettingsUsesStagedModeByDefault) {
    const auto id = create_running_session();

    const auto response = client->Post(("/sessions/" + id + "/blocks/sig0/settings").c_str(),
                                       R"({"frequency":1250.0,"amplitude":0.5})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    EXPECT_EQ(body["session_id"], id);
    EXPECT_EQ(body["block"], "sig0");
    EXPECT_EQ(body["applied_via"], "staged_settings");
    EXPECT_EQ(body["accepted"], true);
    EXPECT_EQ(runtime_manager.last_mode, gr4cp::runtime::BlockSettingsMode::Staged);
    EXPECT_EQ(runtime_manager.set_calls, 1);
    ASSERT_TRUE(runtime_manager.last_patch.contains("frequency"));
    EXPECT_EQ(runtime_manager.last_patch.at("frequency").value_or(0.0), 1250.0);
}

TEST_F(HttpApiTest, GetBlockSettingsReturnsCurrentSettings) {
    const auto id = create_running_session();
    runtime_manager.settings[id]["sig0"] = gr::property_map{
        {"frequency", 1250.0},
        {"amplitude", 0.5},
        {"nested", gr::property_map{{"enabled", true}}},
    };

    const auto response = client->Get(("/sessions/" + id + "/blocks/sig0/settings").c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto body = parse_json(response);
    EXPECT_EQ(body["settings"]["frequency"], 1250.0);
    EXPECT_EQ(body["settings"]["amplitude"], 0.5);
    EXPECT_EQ(body["settings"]["nested"]["enabled"], true);
}

TEST_F(HttpApiTest, PostBlockSettingsOnStoppedSessionReturnsConflict) {
    const auto created = create_session_via_api();

    const auto response = client->Post(("/sessions/" + created["id"].get<std::string>() + "/blocks/sig0/settings").c_str(),
                                       R"({"frequency":1250.0})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 409);
    EXPECT_EQ(parse_json(response)["error"]["code"], "invalid_state");
}

TEST_F(HttpApiTest, GetBlockSettingsOfASessionThatHasNotRunReturnsConflict) {
    const auto created = create_session_via_api();

    const auto response = client->Get(("/sessions/" + created["id"].get<std::string>() + "/blocks/sig0/settings").c_str());

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 409);
    EXPECT_EQ(parse_json(response)["error"]["code"], "invalid_state");
}

TEST_F(HttpApiTest, BlockSettingsUnknownSessionReturnsNotFound) {
    const auto response = client->Get("/sessions/sess_missing/blocks/sig0/settings");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 404);
    EXPECT_EQ(parse_json(response)["error"]["code"], "not_found");
}

TEST_F(HttpApiTest, BlockSettingsUnknownBlockReturnsNotFound) {
    const auto id = create_running_session();
    runtime_manager.set_exception =
        std::make_exception_ptr(gr4cp::runtime::BlockNotFoundError("block not found in running session: missing"));

    const auto response = client->Post(("/sessions/" + id + "/blocks/missing/settings").c_str(),
                                       R"({"frequency":1250.0})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 404);
    EXPECT_EQ(parse_json(response)["error"]["code"], "not_found");
}

TEST_F(HttpApiTest, BlockSettingsInvalidJsonBodyReturnsValidationError) {
    const auto id = create_running_session();

    const auto response = client->Post(("/sessions/" + id + "/blocks/sig0/settings").c_str(),
                                       R"({"frequency":)",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 400);
    EXPECT_EQ(parse_json(response)["error"]["code"], "validation_error");
}

TEST_F(HttpApiTest, BlockSettingsArrayReachesTheRuntimeElementByElement) {
    const auto id = create_running_session();

    const auto response = client->Post(("/sessions/" + id + "/blocks/sig0/settings").c_str(),
                                       R"({"values":[1,2,3]})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 200);
    const auto* values = runtime_manager.last_patch.at("values").get_if<gr::Tensor<gr::pmt::Value>>();
    ASSERT_NE(values, nullptr);
    ASSERT_EQ(values->size(), 3U);
    EXPECT_EQ((*values)[2].value_or(std::int64_t{0}), 3);
}

TEST_F(HttpApiTest, BlockSettingsRuntimeFailureReturnsRuntimeError) {
    const auto id = create_running_session();
    runtime_manager.set_exception = std::make_exception_ptr(std::runtime_error("runtime manager unavailable"));

    const auto response = client->Post(("/sessions/" + id + "/blocks/sig0/settings").c_str(),
                                       R"({"frequency":1250.0})",
                                       "application/json");

    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 500);
    EXPECT_EQ(parse_json(response)["error"]["code"], "runtime_error");
}

TEST_F(HttpApiTest, BlockSettingsNestedObjectRoundTrips) {
    const auto id = create_running_session();

    const auto post_response = client->Post(("/sessions/" + id + "/blocks/sig0/settings").c_str(),
                                            R"({"nested":{"gain":3.0,"enabled":true}})",
                                            "application/json");
    ASSERT_TRUE(post_response);
    ASSERT_EQ(post_response->status, 200);

    const auto get_response = client->Get(("/sessions/" + id + "/blocks/sig0/settings").c_str());
    ASSERT_TRUE(get_response);
    ASSERT_EQ(get_response->status, 200);
    const auto body = parse_json(get_response);
    EXPECT_EQ(body["settings"]["nested"]["gain"], 3.0);
    EXPECT_EQ(body["settings"]["nested"]["enabled"], true);
}

}  // namespace
