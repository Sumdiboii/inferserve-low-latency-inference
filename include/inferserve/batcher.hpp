#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <inferserve/backend.hpp>
#include <inferserve/batch_dispatch_queue.hpp>
#include <inferserve/core_types.hpp>
#include <inferserve/request_admission.hpp>
#include <inferserve/runtime_metrics.hpp>
#include <inferserve/completion_registry.hpp>

namespace inferserve {

class Batcher {
public:
    using RequestBatch = BatchDispatchQueue::RequestBatch;
    using BatchCallback = std::function<void(const RequestBatch&)>;

    Batcher(RequestAdmission& admission,
            Backend& backend,
            std::size_t max_batch_size,
            std::chrono::milliseconds max_batch_delay = std::chrono::milliseconds::zero(),
            RuntimeMetrics* metrics = nullptr,
            CompletionRegistry* completion_registry = nullptr)
        : admission_(admission),
          backend_(&backend),
          max_batch_size_(max_batch_size),
          max_batch_delay_(max_batch_delay),
          metrics_(metrics),
          completion_registry_(completion_registry)
    {
        validate_configuration();
    }

    Batcher(RequestAdmission& admission,
            Backend& backend,
            std::size_t max_batch_size,
            BatchCallback callback,
            std::chrono::milliseconds max_batch_delay = std::chrono::milliseconds::zero(),
            CompletionRegistry* completion_registry = nullptr)
        : admission_(admission),
          backend_(&backend),
          max_batch_size_(max_batch_size),
          callback_(std::move(callback)),
          max_batch_delay_(max_batch_delay),
          completion_registry_(completion_registry)
    {
        validate_configuration();
    }

    Batcher(RequestAdmission& admission,
            std::size_t max_batch_size,
            BatchCallback callback,
            std::chrono::milliseconds max_batch_delay = std::chrono::milliseconds::zero())
        : admission_(admission),
          backend_(nullptr),
          max_batch_size_(max_batch_size),
          callback_(std::move(callback)),
          max_batch_delay_(max_batch_delay)
    {
        validate_configuration();
        if (!callback_) {
            throw std::invalid_argument("batcher callback must be provided");
        }
    }

    Batcher(RequestAdmission& admission,
            BatchDispatchQueue& dispatch_queue,
            std::size_t max_batch_size,
            std::chrono::milliseconds max_batch_delay = std::chrono::milliseconds::zero(),
            RuntimeMetrics* metrics = nullptr,
            CompletionRegistry* completion_registry = nullptr)
        : admission_(admission),
          backend_(nullptr),
          max_batch_size_(max_batch_size),
          dispatch_queue_(&dispatch_queue),
          max_batch_delay_(max_batch_delay),
          metrics_(metrics),
          completion_registry_(completion_registry)
    {
        validate_configuration();
    }

    Batcher(const Batcher&) = delete;
    Batcher& operator=(const Batcher&) = delete;

    ~Batcher() { stop(); }

    void start()
    {
        if (started_) {
            throw std::logic_error("batcher cannot be started more than once");
        }

        started_ = true;
        thread_ = std::thread(&Batcher::run, this);
    }

    void stop()
    {
        admission_.shutdown();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void run()
    {
        while (true) {
            std::optional<Request> first;
            if (pending_request_.has_value()) {
                first = std::move(*pending_request_);
                pending_request_.reset();
            } else {
                first = admission_.pop();
                if (first.has_value()) {
                    mark_dequeued(*first);
                }
            }
            if (!first.has_value()) {
                return;
            }

            RequestBatch batch;
            batch.reserve(max_batch_size_);
            batch.push_back(std::move(*first));

            if (max_batch_delay_ == std::chrono::milliseconds::zero()) {
                Request next(RequestId(0), Data{});
                while (batch.size() < max_batch_size_ && admission_.try_pop(next)) {
                    mark_dequeued(next);
                    if (next.input.size() != batch.front().input.size()) {
                        pending_request_ = std::move(next);
                        break;
                    }
                    batch.push_back(std::move(next));
                    next = Request(RequestId(0), Data{});
                }
            } else {
                const auto deadline = std::chrono::steady_clock::now() + max_batch_delay_;
                while (batch.size() < max_batch_size_) {
                    const auto remaining = deadline - std::chrono::steady_clock::now();
                    if (remaining <= std::chrono::steady_clock::duration::zero()) {
                        break;
                    }

                    std::optional<Request> next = admission_.pop_for(remaining);
                    if (!next.has_value()) {
                        break;
                    }
                    mark_dequeued(*next);
                    if (next->input.size() != batch.front().input.size()) {
                        pending_request_ = std::move(next);
                        break;
                    }
                    batch.push_back(std::move(*next));
                }
            }

            const TimePoint batch_formed = clock_.now();
            for (Request& request : batch) {
                request.batch_formed = batch_formed;
            }
            execute(batch);
        }
    }

    void validate_configuration() const
    {
        if (max_batch_size_ == 0) {
            throw std::invalid_argument("batcher maximum batch size must be positive");
        }
        if (max_batch_delay_ < std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("batcher maximum delay cannot be negative");
        }
    }

    void mark_dequeued(Request& request)
    {
        const TimePoint dequeued = clock_.now();
        request.dequeued = dequeued;
        if (metrics_ != nullptr && request.enqueued.has_value()) {
            metrics_->record_queue_wait(
                std::chrono::duration_cast<std::chrono::nanoseconds>(dequeued - *request.enqueued));
        }
    }

    void execute(RequestBatch& batch)
    {
        if (dispatch_queue_ != nullptr) {
            const std::size_t batch_size = batch.size();
            const BatchDispatchQueue::PushResult result =
                dispatch_queue_->try_push_result(std::move(batch));
            if (result == BatchDispatchQueue::PushResult::Pushed) {
                if (metrics_ != nullptr) {
                    metrics_->record_dispatched_batch(batch_size);
                }
            } else {
                complete_with_status(
                    batch, result == BatchDispatchQueue::PushResult::Full ? Status::QueueFull
                                                                          : Status::InternalError);
            }
            return;
        }

        if (backend_ == nullptr) {
            notify_batch(batch);
            return;
        }

        Batch inputs;
        inputs.reserve(batch.size());
        for (const Request& request : batch) {
            inputs.push_back(request.input);
        }

        const TimePoint exec_start = clock_.now();
        if (metrics_ != nullptr) {
            metrics_->record_dispatched_batch(batch.size());
        }
        for (Request& request : batch) {
            request.exec_start = exec_start;
        }

        try {
            const InferenceResults results = backend_->infer(inputs);
            record_exec_end(batch, exec_start);
            if (results.size() != batch.size()) {
                complete_with_error(batch);
                notify_batch(batch);
                return;
            }

            for (std::size_t index = 0; index < batch.size(); ++index) {
                batch[index].completed = clock_.now();
                batch[index].complete(Response(batch[index].id, Status::Success, results[index]));
                if (completion_registry_ != nullptr) {
                    completion_registry_->record_terminal(
                        batch[index].id, Status::Success, {}, diagnostics_for(batch[index], batch.size()));
                }
            }
            notify_batch(batch);
        } catch (...) {
            record_exec_end(batch, exec_start);
            complete_with_error(batch);
            notify_batch(batch);
        }
    }

    void notify_batch(const RequestBatch& batch) noexcept
    {
        if (callback_) {
            try {
                callback_(batch);
            } catch (...) {
                // Observer failures must not change request results or stop batching.
            }
        }
    }

    void record_exec_end(RequestBatch& batch, TimePoint exec_start)
    {
        const TimePoint exec_end = clock_.now();
        for (Request& request : batch) {
            request.exec_end = exec_end;
        }
        if (metrics_ != nullptr) {
            metrics_->record_execution(
                std::chrono::duration_cast<std::chrono::nanoseconds>(exec_end - exec_start));
        }
    }

    void complete_with_error(RequestBatch& batch)
    {
        complete_with_status(batch, Status::BackendError);
    }

    void complete_with_status(RequestBatch& batch, Status status)
    {
        for (Request& request : batch) {
            request.completed = clock_.now();
            request.complete(Response(request.id, status));
            if (completion_registry_ != nullptr) {
                completion_registry_->record_terminal(
                    request.id,
                    status,
                    status == Status::QueueFull ? "queue full"
                                                : status == Status::InternalError
                                                      ? "internal dispatch error"
                                                      : "backend error",
                    diagnostics_for(request, batch.size()));
            }
        }
    }

    static CompletionDiagnostics diagnostics_for(const Request& request, std::size_t batch_size)
    {
        CompletionDiagnostics diagnostics;
        diagnostics.batch_size = batch_size;
        if (request.enqueued.has_value() && request.dequeued.has_value()) {
            diagnostics.queue_wait =
                std::chrono::duration_cast<std::chrono::nanoseconds>(*request.dequeued - *request.enqueued);
        }
        if (request.dequeued.has_value() && request.batch_formed.has_value()) {
            diagnostics.batch_wait =
                std::chrono::duration_cast<std::chrono::nanoseconds>(*request.batch_formed - *request.dequeued);
        }
        if (request.batch_formed.has_value() && request.exec_start.has_value()) {
            diagnostics.dispatch_wait =
                std::chrono::duration_cast<std::chrono::nanoseconds>(*request.exec_start - *request.batch_formed);
        }
        if (request.exec_start.has_value() && request.exec_end.has_value()) {
            diagnostics.execution =
                std::chrono::duration_cast<std::chrono::nanoseconds>(*request.exec_end - *request.exec_start);
        }
        return diagnostics;
    }

    RequestAdmission& admission_;
    Backend* backend_;
    const std::size_t max_batch_size_;
    BatchCallback callback_;
    BatchDispatchQueue* dispatch_queue_ = nullptr;
    const std::chrono::milliseconds max_batch_delay_;
    RuntimeMetrics* metrics_ = nullptr;
    CompletionRegistry* completion_registry_ = nullptr;
    MonotonicClock clock_;
    std::optional<Request> pending_request_;
    bool started_ = false;
    std::thread thread_;
};

}  // namespace inferserve
