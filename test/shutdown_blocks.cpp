#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

#if defined(__linux__)
#include <dlfcn.h>
#include <semaphore>
#include <string_view>
#include <unistd.h>

// Only the contention test preloads this module. Let the stalled worker take
// the available pipe space just before the real diagnostic write.
static std::binary_semaphore writing_timeout{0};
static std::binary_semaphore pipe_full{0};

extern "C" ssize_t write(int fd, const void* data, size_t size) {
    static auto real_write = reinterpret_cast<decltype(&::write)>(::dlsym(RTLD_NEXT, "write"));
    if (fd == STDERR_FILENO && std::string_view(static_cast<const char*>(data), size).starts_with("gr4cp_server: shutdown timed out")) {
        writing_timeout.release();
        pipe_full.acquire();
    }
    return real_write(fd, data, size);
}
#endif

namespace {
struct Source : gr::Block<Source> {
    using Block::Block;
    gr::PortOut<float> out;
    GR_MAKE_REFLECTABLE(Source, out);

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        std::ranges::fill(output, 1.0F);
        output.publish(output.size());
        return gr::work::Status::OK;
    }
};

// The test asks the process to exit while the worker still owns its first batch.
struct Sink : gr::Block<Sink> {
    using Block::Block;
    gr::PortIn<float> in;
    struct Settings {
        std::string path;
        GR_MAKE_REFLECTABLE(Settings, path);
    } settings;
    GR_MAKE_REFLECTABLE(Sink, in, settings);

    std::jthread worker;

    gr::work::Status processBulk(gr::InputSpanLike auto& input) {
        if (worker.joinable() && std::ifstream(settings.path + ".fail")) {
            return gr::work::Status::ERROR;
        }
        if (!worker.joinable() && !input.empty()) {
            worker = std::jthread([path = settings.path, count = input.size()](std::stop_token token) {
                std::ofstream(path + ".started") << count;
                while (!token.stop_requested()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                std::ofstream(path + ".stopping") << count;
                // Model a worker that cannot complete within the grace period.
                if (std::ifstream(path + ".stall")) {
#if defined(__linux__)
                    if (std::ifstream(path + ".compete")) {
                        const std::string page(::sysconf(_SC_PAGESIZE), 'x');
                        writing_timeout.acquire();
                        std::ignore = ::write(STDERR_FILENO, page.data(), page.size());
                        pipe_full.release();
                    }
#endif
                    std::this_thread::sleep_for(std::chrono::minutes(1));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::ofstream(path) << count;
            });
        }
        std::ignore = input.consume(input.size());
        return gr::work::Status::OK;
    }

    void stop() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
            std::ofstream(settings.path + ".joined") << "stopped";
        }
    }
};

const bool source = gr::globalBlockRegistry().insert<Source>("=test::ShutdownSource");
const bool sink = gr::globalBlockRegistry().insert<Sink>("=test::ShutdownSink");
}  // namespace
