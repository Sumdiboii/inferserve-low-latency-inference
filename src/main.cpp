#include <inferserve/server_runtime.hpp>
#include <inferserve/onnx_runtime_backend.hpp>
#include <inferserve/server_options.hpp>
#include <inferserve/synthetic_backend.hpp>

#include <charconv>
#include <csignal>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string_view>

namespace {

static_assert(std::atomic<bool>::is_always_lock_free,
              "signal handler shutdown flag must use lock-free atomics");
std::atomic<bool> shutdown_requested{false};

void request_shutdown(int)
{
    const int saved_errno = errno;
    shutdown_requested.store(true, std::memory_order_relaxed);
    errno = saved_errno;
}

}  // namespace

static_assert(__cplusplus >= 202002L);

namespace {

void print_usage()
{
    std::cerr << "Usage:\n"
                 "  inferserve [port] [--backend synthetic|onnx] [--model <path>] [--worker-count <N>] [--max-batch-size <N>] [--max-batch-delay-ms <N>]\n"
                 "  inferserve --backend onnx --model <path> [--worker-count <N>] [--max-batch-size <N>] [--max-batch-delay-ms <N>] [port]\n";
}

}  // namespace

int main(int argc, char* argv[])
{
    inferserve::ServerOptions options;
    std::string error;
    if (!inferserve::parse_server_options(argc, argv, options, error)) {
        std::cerr << error << '\n';
        print_usage();
        return 1;
    }
    if (options.help) {
        print_usage();
        return 0;
    }

    try {
        inferserve::SyntheticBackend synthetic_backend;
        inferserve::OnnxRuntimeBackend onnx_backend(options.model_path);
        inferserve::Backend& backend = options.backend == inferserve::ServerBackend::OnnxRuntime
                                           ? static_cast<inferserve::Backend&>(onnx_backend)
                                           : static_cast<inferserve::Backend&>(synthetic_backend);
        inferserve::ServerRuntime server(backend, options.port, options.max_batch_size,
                                         options.max_batch_delay, options.worker_count);
        if (std::signal(SIGINT, request_shutdown) == SIG_ERR ||
            std::signal(SIGTERM, request_shutdown) == SIG_ERR) {
            std::cerr << "Failed to register shutdown signal handlers\n";
            return 1;
        }
        std::cout << "InferServe listening on port " << server.port() << '\n';
        server.run(&shutdown_requested);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
