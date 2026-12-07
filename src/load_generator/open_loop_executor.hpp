#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace inferserve::load_generator {

inline constexpr std::size_t kOpenLoopWorkerCount = 4;
inline constexpr std::size_t kMaxOpenLoopConcurrency = 64;
inline constexpr std::size_t kOpenLoopPendingRequestCapacity = 1024;
inline constexpr std::size_t kOpenLoopPendingCompletionCapacity = 1024;

struct RequestResult {
    // HTTP 202 confirms admission, while a terminal HTTP 200 confirms inference completion observed by the client.
    bool success = true;
    int http_status = 0;
    std::string error;
    bool dispatched = true;
    bool terminal_failure = false;
    bool completion_result_missing = false;
    bool http_acknowledged = false;
    std::optional<std::size_t> server_batch_size;
    std::optional<std::uint64_t> server_queue_wait_ns;
    std::optional<std::uint64_t> server_batch_wait_ns;
    std::optional<std::uint64_t> server_dispatch_wait_ns;
    std::optional<std::uint64_t> server_execution_ns;
    std::optional<std::chrono::steady_clock::time_point> socket_send;
    std::size_t polling_request_count = 0;
    std::size_t tcp_connection_count = 0;

    RequestResult(bool is_success = true, int status = 0, std::string message = {},
                  bool was_dispatched = true, bool had_terminal_failure = false,
                  bool was_http_acknowledged = false,
                  std::optional<std::size_t> batch_size = std::nullopt,
                  std::optional<std::uint64_t> queue_wait_ns = std::nullopt,
                  std::optional<std::uint64_t> batch_wait_ns = std::nullopt,
                  std::optional<std::uint64_t> dispatch_wait_ns = std::nullopt,
                  std::optional<std::uint64_t> execution_ns = std::nullopt,
                  bool was_completion_result_missing = false,
                  std::size_t polls = 0,
                  std::size_t tcp_connections = 0)
        : success(is_success), http_status(status), error(std::move(message)),
          dispatched(was_dispatched), terminal_failure(had_terminal_failure),
          completion_result_missing(was_completion_result_missing),
          http_acknowledged(was_http_acknowledged), server_batch_size(batch_size),
          server_queue_wait_ns(queue_wait_ns), server_batch_wait_ns(batch_wait_ns),
          server_dispatch_wait_ns(dispatch_wait_ns), server_execution_ns(execution_ns),
          polling_request_count(polls), tcp_connection_count(tcp_connections)
    {
    }
};

struct RequestTimestamps {
    std::size_t request_index = 0;
    std::chrono::steady_clock::time_point generator_start{};
    std::chrono::steady_clock::time_point scheduled_arrival{};
    std::chrono::steady_clock::time_point actual_send{};
    std::chrono::steady_clock::time_point completion{};
    RequestResult result{};
    std::optional<std::chrono::steady_clock::time_point> socket_send;
    bool pending_request_queue_saturated = false;
    bool pending_completion_queue_saturated = false;

    RequestTimestamps() = default;

    RequestTimestamps(std::size_t index, std::chrono::steady_clock::time_point start,
                      std::chrono::steady_clock::time_point scheduled,
                      std::chrono::steady_clock::time_point callback_start,
                      std::chrono::steady_clock::time_point finished,
                      RequestResult request_result = {},
                      std::optional<std::chrono::steady_clock::time_point> send_time = std::nullopt,
                      bool request_queue_saturated = false,
                      bool completion_queue_saturated = false)
        : request_index(index), generator_start(start), scheduled_arrival(scheduled),
          actual_send(callback_start), completion(finished), result(std::move(request_result)),
          socket_send(send_time), pending_request_queue_saturated(request_queue_saturated),
          pending_completion_queue_saturated(completion_queue_saturated)
    {
    }
};

struct RequestSubmission {
    RequestResult result;
    std::function<RequestResult()> await_completion;
    std::optional<std::chrono::steady_clock::time_point> socket_send;
    struct Metrics {
        std::size_t polling_requests = 0;
        std::size_t tcp_connections = 0;
    };
    std::shared_ptr<Metrics> metrics;

    RequestSubmission() = default;

    RequestSubmission(RequestResult request_result, std::function<RequestResult()> completion = {},
                      std::optional<std::chrono::steady_clock::time_point> send_time = std::nullopt,
                      std::shared_ptr<Metrics> transport_metrics = {})
        : result(std::move(request_result)), await_completion(std::move(completion)), socket_send(send_time),
          metrics(std::move(transport_metrics))
    {
    }
};

[[nodiscard]] std::vector<RequestTimestamps> execute_open_loop(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<void(std::size_t, double)>& execute_request,
    std::size_t concurrency = kOpenLoopWorkerCount);
[[nodiscard]] std::vector<RequestTimestamps> execute_open_loop_with_results(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<RequestResult(std::size_t, double)>& execute_request,
    std::size_t concurrency = kOpenLoopWorkerCount);
[[nodiscard]] std::vector<RequestTimestamps> execute_open_loop_async_with_results(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<RequestSubmission(std::size_t, double)>& submit_request,
    std::size_t concurrency = kOpenLoopWorkerCount);
}  // namespace inferserve::load_generator
