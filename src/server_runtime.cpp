#include <inferserve/server_runtime.hpp>

#include <inferserve/batcher.hpp>
#include <inferserve/batch_worker_pool.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <stdexcept>

namespace inferserve {
namespace {

constexpr std::size_t kRuntimeMaxBatchSize = 32;

}  // namespace

ServerRuntime::ServerRuntime(Backend& backend, std::uint16_t port)
    : ServerRuntime(backend, port, kRuntimeMaxBatchSize)
{
}

ServerRuntime::ServerRuntime(Backend& backend, std::uint16_t port,
                            std::size_t max_batch_size,
                            std::chrono::milliseconds max_batch_delay,
                            std::size_t worker_count)
    : max_batch_size_(max_batch_size),
      max_batch_delay_(max_batch_delay),
      worker_count_(worker_count),
      backend_(backend),
      server_(admission_, port, &completion_registry_, &metrics_)
{
}

void ServerRuntime::run(const std::atomic<bool>* shutdown_requested)
{
    if (has_run_) {
        throw std::logic_error("server runtime cannot be run more than once");
    }
    has_run_ = true;

    backend_.load();
    if (max_batch_size_ == 0 || worker_count_ == 0) {
        throw std::invalid_argument("maximum batch size and worker count must be positive");
    }
    const std::size_t max_batch_size =
        std::min({backend_.max_batch_size(), max_batch_size_, kRuntimeMaxBatchSize});
    batcher_ = std::make_unique<Batcher>(admission_, dispatch_queue_, max_batch_size,
                                         max_batch_delay_, &metrics_,
                                         &completion_registry_);
    workers_ = std::make_unique<BatchWorkerPool>(
        dispatch_queue_, backend_, worker_count_, &metrics_, &completion_registry_);
    workers_->start();
    workers_started_ = true;

    try {
        batcher_->start();
        server_.run(shutdown_requested);
    } catch (...) {
        stop_processing();
        throw;
    }
    stop_processing();
}

void ServerRuntime::stop_processing() noexcept
{
    if (batcher_) {
        batcher_->stop();
    } else {
        admission_.shutdown();
    }
    if (workers_started_) {
        workers_->shutdown();
        workers_->join();
        workers_started_ = false;
    }
}

}  // namespace inferserve
