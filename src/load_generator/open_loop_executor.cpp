#include "open_loop_executor.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <stdexcept>
#include <mutex>
#include <thread>
#include <vector>

namespace inferserve::load_generator {
namespace {

struct ScheduledRequest {
    std::size_t index;
    double scheduled_seconds;
    std::chrono::steady_clock::time_point scheduled_arrival;
};

}  // namespace

std::vector<RequestTimestamps> execute_open_loop_with_results(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<RequestResult(std::size_t, double)>& execute_request,
    std::size_t concurrency)
{
    using Clock = std::chrono::steady_clock;
    if (concurrency == 0) {
        throw std::invalid_argument("open-loop concurrency must be greater than zero");
    }
    const auto schedule_start = Clock::now();
    std::vector<RequestTimestamps> records(scheduled_arrivals_seconds.size());
    std::vector<std::exception_ptr> callback_errors(scheduled_arrivals_seconds.size());
    std::deque<ScheduledRequest> pending_requests;
    std::mutex queue_mutex;
    std::condition_variable request_available;
    bool scheduling_complete = false;

    const std::size_t worker_count = std::min(concurrency, scheduled_arrivals_seconds.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    try {
        for (std::size_t worker_index = 0; worker_index < worker_count; ++worker_index) {
            workers.emplace_back([&] {
                while (true) {
                    ScheduledRequest request{};
                    {
                        std::unique_lock lock(queue_mutex);
                        request_available.wait(lock, [&] {
                            return scheduling_complete || !pending_requests.empty();
                        });
                        if (pending_requests.empty()) {
                            return;
                        }
                        request = pending_requests.front();
                        pending_requests.pop_front();
                    }

                    const auto actual_send = Clock::now();
                    RequestResult result;
                    try {
                        result = execute_request(request.index, request.scheduled_seconds);
                    } catch (...) {
                        callback_errors[request.index] = std::current_exception();
                        result = RequestResult{false, 0, "request callback failed"};
                    }
                    const auto completion = Clock::now();
                    records[request.index] = RequestTimestamps{
                        request.index, schedule_start, request.scheduled_arrival, actual_send, completion,
                        std::move(result)};
                }
            });
        }
    } catch (...) {
        {
            std::lock_guard lock(queue_mutex);
            scheduling_complete = true;
        }
        request_available.notify_all();
        for (std::thread& worker : workers) {
            worker.join();
        }
        throw;
    }

    std::exception_ptr scheduling_error;
    try {
        for (std::size_t index = 0; index < scheduled_arrivals_seconds.size(); ++index) {
            const double scheduled_seconds = scheduled_arrivals_seconds[index];
            const auto offset = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double>(scheduled_seconds));
            const auto scheduled_arrival = schedule_start + offset;
            std::this_thread::sleep_until(scheduled_arrival);
            bool queued = false;
            {
                std::lock_guard lock(queue_mutex);
                if (pending_requests.size() < kOpenLoopPendingRequestCapacity) {
                    pending_requests.push_back({index, scheduled_seconds, scheduled_arrival});
                    queued = true;
                }
            }
            if (queued) {
                request_available.notify_one();
            } else {
                const auto dispatch_attempt = Clock::now();
                records[index] = RequestTimestamps{
                    index, schedule_start, scheduled_arrival, dispatch_attempt, dispatch_attempt,
                    RequestResult{false, 0, "request not dispatched: pending queue is full", false}};
                records[index].pending_request_queue_saturated = true;
            }
        }
    } catch (...) {
        scheduling_error = std::current_exception();
    }

    {
        std::lock_guard lock(queue_mutex);
        scheduling_complete = true;
    }
    request_available.notify_all();
    for (std::thread& worker : workers) {
        worker.join();
    }

    if (scheduling_error) {
        std::rethrow_exception(scheduling_error);
    }
    for (const std::exception_ptr& callback_error : callback_errors) {
        if (callback_error) {
            std::rethrow_exception(callback_error);
        }
    }
    return records;
}

std::vector<RequestTimestamps> execute_open_loop(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<void(std::size_t, double)>& execute_request,
    std::size_t concurrency)
{
    return execute_open_loop_with_results(scheduled_arrivals_seconds, [&](std::size_t index, double scheduled_time) {
        execute_request(index, scheduled_time);
        return RequestResult{};
    }, concurrency);
}

std::vector<RequestTimestamps> execute_open_loop_async_with_results(
    const std::vector<double>& scheduled_arrivals_seconds,
    const std::function<RequestSubmission(std::size_t, double)>& submit_request,
    std::size_t concurrency)
{
    using Clock = std::chrono::steady_clock;
    if (concurrency == 0) {
        throw std::invalid_argument("open-loop concurrency must be greater than zero");
    }

    const auto schedule_start = Clock::now();
    std::vector<RequestTimestamps> records(scheduled_arrivals_seconds.size());
    std::vector<std::exception_ptr> callback_errors(scheduled_arrivals_seconds.size());
    std::deque<ScheduledRequest> pending_requests;
    struct CompletionTask {
        ScheduledRequest request;
        Clock::time_point actual_send;
        RequestSubmission submission;
        bool completion_queue_saturated = false;
    };
    std::deque<CompletionTask> pending_completions;
    std::mutex queue_mutex;
    std::condition_variable request_available;
    std::condition_variable completion_available;
    std::condition_variable completion_space_available;
    bool scheduling_complete = false;
    const std::size_t worker_count = std::min(concurrency, scheduled_arrivals_seconds.size());
    std::size_t submission_workers_remaining = worker_count;
    std::vector<std::thread> submission_workers;
    std::vector<std::thread> completion_workers;

    const auto submission_worker = [&] {
        while (true) {
            ScheduledRequest request{};
            {
                std::unique_lock lock(queue_mutex);
                request_available.wait(lock, [&] {
                    return scheduling_complete || !pending_requests.empty();
                });
                if (pending_requests.empty()) {
                    break;
                }
                request = pending_requests.front();
                pending_requests.pop_front();
            }

            const auto actual_send = Clock::now();
            try {
                RequestSubmission submission = submit_request(request.index, request.scheduled_seconds);
                if (submission.await_completion) {
                    std::unique_lock lock(queue_mutex);
                    const bool queue_was_full = pending_completions.size() >= kOpenLoopPendingCompletionCapacity;
                    completion_space_available.wait(lock, [&] {
                        return pending_completions.size() < kOpenLoopPendingCompletionCapacity;
                    });
                    pending_completions.push_back(
                        CompletionTask{request, actual_send, std::move(submission), queue_was_full});
                    lock.unlock();
                    completion_available.notify_one();
                } else {
                    const auto completion = Clock::now();
                    if (submission.metrics) {
                        submission.result.polling_request_count = submission.metrics->polling_requests;
                        submission.result.tcp_connection_count = submission.metrics->tcp_connections;
                    }
                    records[request.index] = RequestTimestamps{
                        request.index, schedule_start, request.scheduled_arrival, actual_send, completion,
                        std::move(submission.result), submission.socket_send};
                }
            } catch (...) {
                callback_errors[request.index] = std::current_exception();
                const auto completion = Clock::now();
                records[request.index] = RequestTimestamps{
                    request.index, schedule_start, request.scheduled_arrival, actual_send, completion,
                    RequestResult{false, 0, "request callback failed"}};
            }
        }

        {
            std::lock_guard lock(queue_mutex);
            --submission_workers_remaining;
        }
        completion_available.notify_all();
    };

    const auto completion_worker = [&] {
        while (true) {
            CompletionTask task{};
            {
                std::unique_lock lock(queue_mutex);
                completion_available.wait(lock, [&] {
                    return submission_workers_remaining == 0 || !pending_completions.empty();
                });
                if (pending_completions.empty()) {
                    return;
                }
                task = std::move(pending_completions.front());
                pending_completions.pop_front();
            }
            completion_space_available.notify_one();

            RequestResult result;
            try {
                result = task.submission.await_completion();
                result.http_acknowledged =
                    result.http_acknowledged || task.submission.result.http_acknowledged;
            } catch (...) {
                callback_errors[task.request.index] = std::current_exception();
                result = RequestResult{false, 0, "request completion callback failed"};
            }
            result.http_acknowledged =
                result.http_acknowledged || task.submission.result.http_acknowledged;
            if (task.submission.metrics) {
                result.polling_request_count = task.submission.metrics->polling_requests;
                result.tcp_connection_count = task.submission.metrics->tcp_connections;
            }
            const auto completion = Clock::now();
            records[task.request.index] = RequestTimestamps{
                task.request.index, schedule_start, task.request.scheduled_arrival, task.actual_send, completion,
                std::move(result), task.submission.socket_send, false, task.completion_queue_saturated};
        }
    };

    submission_workers.reserve(worker_count);
    try {
        for (std::size_t index = 0; index < worker_count; ++index) {
            submission_workers.emplace_back(submission_worker);
        }
    } catch (...) {
        {
            std::lock_guard lock(queue_mutex);
            submission_workers_remaining = submission_workers.size();
            scheduling_complete = true;
        }
        request_available.notify_all();
        for (std::thread& worker : submission_workers) {
            worker.join();
        }
        throw;
    }

    completion_workers.reserve(worker_count);
    try {
        for (std::size_t index = 0; index < worker_count; ++index) {
            completion_workers.emplace_back(completion_worker);
        }
    } catch (...) {
        {
            std::lock_guard lock(queue_mutex);
            scheduling_complete = true;
        }
        request_available.notify_all();
        completion_available.notify_all();
        for (std::thread& worker : submission_workers) {
            worker.join();
        }
        completion_available.notify_all();
        for (std::thread& worker : completion_workers) {
            worker.join();
        }
        throw;
    }

    std::exception_ptr scheduling_error;
    try {
        for (std::size_t index = 0; index < scheduled_arrivals_seconds.size(); ++index) {
            const double scheduled_seconds = scheduled_arrivals_seconds[index];
            const auto offset = std::chrono::duration_cast<Clock::duration>(
                std::chrono::duration<double>(scheduled_seconds));
            const auto scheduled_arrival = schedule_start + offset;
            std::this_thread::sleep_until(scheduled_arrival);
            bool queued = false;
            {
                std::lock_guard lock(queue_mutex);
                if (pending_requests.size() < kOpenLoopPendingRequestCapacity) {
                    pending_requests.push_back({index, scheduled_seconds, scheduled_arrival});
                    queued = true;
                }
            }
            if (queued) {
                request_available.notify_one();
            } else {
                const auto dispatch_attempt = Clock::now();
                records[index] = RequestTimestamps{
                    index, schedule_start, scheduled_arrival, dispatch_attempt, dispatch_attempt,
                    RequestResult{false, 0, "request not dispatched: pending queue is full", false}};
                records[index].pending_request_queue_saturated = true;
            }
        }
    } catch (...) {
        scheduling_error = std::current_exception();
    }

    {
        std::lock_guard lock(queue_mutex);
        scheduling_complete = true;
    }
    request_available.notify_all();
    for (std::thread& worker : submission_workers) {
        worker.join();
    }
    completion_available.notify_all();
    completion_space_available.notify_all();
    for (std::thread& worker : completion_workers) {
        worker.join();
    }

    if (scheduling_error) {
        std::rethrow_exception(scheduling_error);
    }
    for (const std::exception_ptr& callback_error : callback_errors) {
        if (callback_error) {
            std::rethrow_exception(callback_error);
        }
    }
    return records;
}

}  // namespace inferserve::load_generator
