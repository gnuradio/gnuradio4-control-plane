#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/BlockRegistry.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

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
