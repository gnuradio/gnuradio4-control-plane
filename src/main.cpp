#include "gr4cp/app/block_catalog_service.hpp"
#include "gr4cp/app/block_settings_service.hpp"
#include "gr4cp/app/scheduler_catalog_service.hpp"
#include "gr4cp/app/session_service.hpp"
#include "gr4cp/app/session_stream_service.hpp"
#include "gr4cp/api/http_server.hpp"
#include "gr4cp/catalog/gr4_block_catalog_provider.hpp"
#include "gr4cp/catalog/gr4_scheduler_catalog_provider.hpp"
#include "gr4cp/runtime/gr4_runtime_manager.hpp"
#include "gr4cp/runtime/plugin_loader.hpp"
#include "gr4cp/storage/in_memory_session_repository.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>

#if !defined(_WIN32)
#include <pthread.h>
#include <unistd.h>
#endif

#include <httplib.h>

namespace {

#if defined(GR4CP_HAVE_GNURADIO4) && !defined(_WIN32)
// An arbitrary worker can receive the signal. Only lock-free atomic operations belong here.
std::atomic_flag terminating = ATOMIC_FLAG_INIT;

void request_shutdown(int) noexcept {
    terminating.test_and_set(std::memory_order_relaxed);
}

// Only this thread can block on stderr. Start it before loading plugins so
// timeout handling needs neither thread creation nor a change to shared fd flags.
void report_timeout(std::stop_token done, std::atomic_flag& wake) {
    std::stop_callback cancel(done, [&] {
        wake.test_and_set();
        wake.notify_one();
    });
    wake.wait(false);
    if (done.stop_requested()) {
        return;
    }

    // A closed log pipe must not replace the timeout status with SIGPIPE.
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &blocked, nullptr) == 0) {
        constexpr char message[] = "gr4cp_server: shutdown timed out after 15 seconds, exiting with code 124\n";
        std::ignore = ::write(STDERR_FILENO, message, sizeof(message) - 1);
    }
    std::_Exit(124);
}

void monitor_shutdown(std::stop_token done, std::stop_source listener, std::atomic_flag& report) {
    using namespace std::chrono_literals;
    while (!terminating.test(std::memory_order_relaxed)) {
        if (done.stop_requested()) {
            return;
        }
        std::this_thread::sleep_for(20ms);
    }
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    listener.request_stop();
    // Never detach a stuck worker and unload its code. Bound the entire teardown, including destructors.
    while (!done.stop_requested()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            // Let the reporter exit immediately on success. Never join a blocked write.
            report.test_and_set();
            report.notify_one();
            std::this_thread::sleep_until(deadline + 250ms);
            std::_Exit(124);
        }
        std::this_thread::sleep_for(20ms);
    }
}
#endif

void configure_managed_stdio() {
    const char* stream_stdio = std::getenv("GR4CP_STREAM_STDIO");
    if (stream_stdio == nullptr || std::string_view(stream_stdio) != "1") {
        return;
    }

#if defined(_WIN32)
    // the MSVC runtime has no line buffering (_IOLBF buffers fully), and it ends the process on a size below 2
    (void)std::setvbuf(stdout, nullptr, _IONBF, 0);
#else
    (void)std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    (void)std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
}

[[noreturn]] void report_terminate() noexcept {
    std::cerr << "gr4cp_server: fatal: std::terminate called";
    const auto exception = std::current_exception();
    if (exception) {
        try {
            std::rethrow_exception(exception);
        } catch (const std::exception& error) {
            std::cerr << " with active exception: " << error.what();
        } catch (...) {
            std::cerr << " with an unknown active exception";
        }
    } else {
        std::cerr << " without an active exception";
    }
    std::cerr << '\n';
    std::cerr.flush();
    std::abort();
}

void write_port_file(const char* path, int port) {
    if (path == nullptr || path[0] == '\0') {
        return;
    }

    std::ofstream output(path, std::ios::trunc);
    if (!output) {
        throw std::runtime_error(std::string("failed to open GR4CP_PORT_FILE: ") + path);
    }
    output << port << '\n';
    output.close();
    if (!output) {
        throw std::runtime_error(std::string("failed to write GR4CP_PORT_FILE: ") + path);
    }
}

void print_usage(std::ostream& output) {
    output << "Usage: gr4cp_server [--help]\n"
              "\n"
              "Serves the GNU Radio 4 control plane's REST API over HTTP.\n"
              "\n"
              "Environment:\n"
              "  GR4CP_PORT                    port to listen on, 8080 by default; 0 selects a free\n"
              "                                loopback port\n"
              "  GR4CP_HOST                    IP address or localhost to listen on, 127.0.0.1 by\n"
              "                                default; 0.0.0.0 selects every IPv4 interface. Not\n"
              "                                used when GR4CP_PORT=0\n"
              "  GR4CP_PORT_FILE               file that receives the port GR4CP_PORT=0 selected\n"
              "  GNURADIO4_PLUGIN_DIRECTORIES  colon-separated plugin directories, searched first\n"
              "  GR4CP_STREAM_STDIO            1 for line-buffered standard output\n"
              "  GR4CP_STREAM_DEBUG            nonzero to log stream routing to standard error\n"
              "  GR4CP_PROXY_DEBUG             nonzero to log each proxied request to standard error\n";
#if defined(GR4CP_HAVE_GNURADIO4)
    output << "\nPlugin directories, in search order:\n";
    for (const auto& directory : gr4cp::runtime::plugin_directories()) {
        output << "  " << directory << '\n';
    }
#endif
}

}  // namespace

int main(int argc, char** argv) {
    configure_managed_stdio();
    std::set_terminate(report_terminate);

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            print_usage(std::cout);
            return 0;
        }
        std::cerr << "gr4cp_server: unknown argument: " << argument << '\n';
        print_usage(std::cerr);
        return 2;
    }

    try {
#if !defined(GR4CP_HAVE_GNURADIO4)
        std::cerr << "GNU Radio 4 catalog support is not built. Configure with GR4CP_ENABLE_GR4_CATALOG=ON "
                     "and a working gnuradio4 installation.\n";
        return 1;
#else
        std::stop_source shutdown;
#if !defined(_WIN32)
        struct sigaction action{};
        action.sa_handler = request_shutdown;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGTERM, &action, nullptr) != 0 || sigaction(SIGINT, &action, nullptr) != 0) {
            throw std::runtime_error("unable to install shutdown handlers");
        }
        // Construct first so the monitor outlives the listener, runtime and plugins.
        std::atomic_flag report = ATOMIC_FLAG_INIT;
        std::jthread reporter(report_timeout, std::ref(report));
        std::jthread monitor(monitor_shutdown, shutdown, std::ref(report));
#endif
        std::shared_ptr<gr::PluginLoader> loader;
        try {
            loader = gr4cp::runtime::load_plugins();
        } catch (const gr4cp::runtime::PluginLoadError& error) {
            std::cerr << "gr4cp_server: " << error.what() << '\n';
            return 1;
        }

        gr4cp::storage::InMemorySessionRepository repository;
        gr4cp::runtime::Gr4RuntimeManager runtime_manager(loader);
        gr4cp::app::SessionService session_service(repository, runtime_manager);
        gr4cp::app::SessionStreamService session_stream_service;
        gr4cp::app::BlockSettingsService block_settings_service(session_service, runtime_manager);
        gr4cp::catalog::Gr4BlockCatalogProvider block_catalog_provider(loader);
        gr4cp::app::BlockCatalogService block_catalog_service(block_catalog_provider);
        gr4cp::catalog::Gr4SchedulerCatalogProvider scheduler_catalog_provider(loader);
        gr4cp::app::SchedulerCatalogService scheduler_catalog_service(scheduler_catalog_provider);

        gr4cp::api::HttpServer server(session_service,
                                      session_stream_service,
                                      block_catalog_service,
                                      scheduler_catalog_service,
                                      block_settings_service);

        const char* port_env = std::getenv("GR4CP_PORT");
        const int requested_port = port_env != nullptr ? std::stoi(port_env) : 8080;
        int listen_port = requested_port;

        if (requested_port == 0) {
            listen_port = server.bind_to_any_port("127.0.0.1");
            if (listen_port <= 0) {
                std::cerr << "gr4cp_server: failed to reserve an available loopback port\n";
                return 1;
            }
            write_port_file(std::getenv("GR4CP_PORT_FILE"), listen_port);
            std::cout << "Reserved 127.0.0.1:" << listen_port << '\n';
        }

        try {
            std::cout << "Loading GNU Radio 4 block catalog..." << std::endl;
            (void)block_catalog_service.list();
            std::cout << "Using GNU Radio 4-backed block catalog\n";
            std::cout << "Loading GNU Radio 4 scheduler catalog..." << std::endl;
            (void)scheduler_catalog_service.list();
            std::cout << "Using GNU Radio 4-backed scheduler catalog\n";
        } catch (const gr4cp::catalog::CatalogLoadError& error) {
            std::cerr << "GNU Radio 4 catalog initialization failed: " << error.what() << '\n';
            return 1;
        } catch (const gr4cp::catalog::SchedulerCatalogLoadError& error) {
            std::cerr << "GNU Radio 4 scheduler catalog initialization failed: " << error.what() << '\n';
            return 1;
        }

        const char* host_env = std::getenv("GR4CP_HOST");
        const bool host_named = requested_port != 0 && host_env != nullptr && host_env[0] != '\0';
        const std::string listen_host = host_named ? host_env : "127.0.0.1";
        std::cout << "Listening on " << listen_host << ':' << listen_port << '\n';
        const bool listened =
            requested_port == 0 ? server.listen_after_bind(shutdown.get_token())
                                : server.listen(listen_host, listen_port, shutdown.get_token());
        if (!listened) {
            std::cerr << "gr4cp_server: HTTP server stopped because listen failed on " << listen_host << ':'
                      << listen_port << (host_named ? "; GR4CP_HOST takes an IP address or localhost" : "") << '\n';
            return 1;
        }
        return runtime_manager.shutdown() ? 0 : 1;
#endif
    } catch (const std::exception& error) {
        std::cerr << "gr4cp_server: fatal unhandled exception: " << error.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "gr4cp_server: fatal unknown exception\n";
        return 1;
    }
}
