#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include <inferserve/bounded_queue.hpp>
#include <inferserve/request_admission.hpp>
#include <inferserve/runtime_metrics.hpp>

namespace inferserve {

class CompletionRegistry;

class HttpServer {
public:
    HttpServer(RequestAdmission& admission, std::uint16_t port);
    HttpServer(RequestAdmission& admission, std::uint16_t port, CompletionRegistry* completion_registry);
    HttpServer(RequestAdmission& admission, std::uint16_t port,
               CompletionRegistry* completion_registry, RuntimeMetrics* metrics);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    void run(const std::atomic<bool>* shutdown_requested = nullptr);
    void stop() noexcept;

private:
    int socket_ = -1;
    std::uint16_t port_ = 0;
    RequestAdmission& admission_;
    CompletionRegistry* completion_registry_ = nullptr;
    RuntimeMetrics* metrics_ = nullptr;
    BoundedQueue<int> clients_{64};
    std::atomic<std::uint64_t> next_request_id_{1};
    std::atomic<bool> stopping_{false};
};

}  // namespace inferserve
