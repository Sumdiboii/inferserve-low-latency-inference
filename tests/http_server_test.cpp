#include <gtest/gtest.h>

#include <inferserve/backend.hpp>
#include <inferserve/batcher.hpp>
#include <inferserve/batch_dispatch_queue.hpp>
#include <inferserve/batch_worker_pool.hpp>
#include <inferserve/http_server.hpp>
#include <inferserve/onnx_runtime_backend.hpp>
#include <inferserve/server_runtime.hpp>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <condition_variable>
#include <cstddef>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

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

class RecordingOnnxBackend final : public inferserve::Backend {
public:
    explicit RecordingOnnxBackend(std::string model_path) : backend_(std::move(model_path)) {}

    void load() override { backend_.load(); }

    [[nodiscard]] inferserve::InferenceResults infer(const inferserve::Batch& batch) override
    {
        inferserve::InferenceResults results = backend_.infer(batch);
        result_promise_.set_value(results);
        return results;
    }

    [[nodiscard]] std::size_t max_batch_size() const override { return backend_.max_batch_size(); }
    [[nodiscard]] std::string_view name() const noexcept override { return backend_.name(); }
    [[nodiscard]] std::future<inferserve::InferenceResults> result() { return result_promise_.get_future(); }

private:
    inferserve::OnnxRuntimeBackend backend_;
    std::promise<inferserve::InferenceResults> result_promise_;
};

class ConcurrentRuntimeBackend final : public inferserve::Backend {
public:
    void load() override {}

    [[nodiscard]] inferserve::InferenceResults infer(const inferserve::Batch& batch) override
    {
        std::unique_lock lock(mutex_);
        ++active_;
        maximum_active_ = std::max(maximum_active_, active_);
        if (maximum_active_ >= 2 && !two_workers_entered_) {
            two_workers_entered_ = true;
            two_workers_entered_promise_.set_value();
        }
        condition_.wait(lock, [this] { return released_; });
        --active_;
        return inferserve::InferenceResults(batch.size(), inferserve::Data{1.0F});
    }

    [[nodiscard]] std::size_t max_batch_size() const override { return 1; }
    [[nodiscard]] std::string_view name() const noexcept override { return "concurrent-runtime-test"; }
    [[nodiscard]] std::future<void> two_workers_entered()
    {
        return two_workers_entered_promise_.get_future();
    }
    void release()
    {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        condition_.notify_all();
    }
    [[nodiscard]] std::size_t maximum_active() const
    {
        std::lock_guard lock(mutex_);
        return maximum_active_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::promise<void> two_workers_entered_promise_;
    std::size_t active_ = 0;
    std::size_t maximum_active_ = 0;
    bool two_workers_entered_ = false;
    bool released_ = false;
};

std::string get_response(std::uint16_t port, const std::string& request)
{
    const int socket = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(socket, 0);
    if (socket < 0) {
        return {};
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(socket);
        ADD_FAILURE() << "could not connect to HTTP server";
        return {};
    }

    const ssize_t sent = ::send(socket, request.data(), request.size(), 0);
    EXPECT_EQ(sent, static_cast<ssize_t>(request.size()));
    std::string response;
    char buffer[1024];
    ssize_t received = 0;
    while ((received = ::recv(socket, buffer, sizeof(buffer), 0)) > 0) {
        response.append(buffer, static_cast<std::size_t>(received));
    }
    ::close(socket);
    return response;
}

std::string read_socket_response(int socket, int timeout_ms)
{
    pollfd event{socket, POLLIN, 0};
    if (::poll(&event, 1, timeout_ms) <= 0) {
        return {};
    }

    std::string response;
    char buffer[512];
    ssize_t received = 0;
    while ((received = ::recv(socket, buffer, sizeof(buffer), 0)) > 0) {
        response.append(buffer, static_cast<std::size_t>(received));
    }
    return response;
}

std::string post_infer(std::uint16_t port, const std::string& body)
{
    return get_response(port,
        "POST /infer HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\n\r\n" + body);
}

TEST(HttpServer, RegistersHealthAndInferenceEndpoints)
{
    inferserve::RequestAdmission admission(1);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    const std::string health = get_response(server.port(), "GET /health?check=1 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(health.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(health.find("Connection: close"), std::string::npos);
    EXPECT_NE(health.find("{\"status\":\"ok\"}"), std::string::npos);

    const std::string body = "{\"input\":[1.5,-2,3]}";
    const std::string inference = post_infer(server.port(), body);
    EXPECT_NE(inference.find("HTTP/1.1 202 Accepted"), std::string::npos);

    const std::string invalid = post_infer(server.port(), "{\"input\":[]}");
    EXPECT_NE(invalid.find("HTTP/1.1 400 Bad Request"), std::string::npos);
    EXPECT_NE(invalid.find("invalid inference input"), std::string::npos);

    const std::string full = post_infer(server.port(), body);
    EXPECT_NE(full.find("HTTP/1.1 503 Service Unavailable"), std::string::npos);
    EXPECT_NE(full.find("request was not accepted"), std::string::npos);

    inferserve::Request queued(inferserve::RequestId(0), {});
    const bool was_queued = admission.try_pop(queued);
    inferserve::Request rejected(inferserve::RequestId(0), {});
    const bool rejection_was_queued = admission.try_pop(rejected);
    server.stop();
    server_thread.join();

    ASSERT_TRUE(was_queued);
    EXPECT_EQ(queued.id, inferserve::RequestId(1));
    EXPECT_EQ(queued.input, (inferserve::Data{1.5F, -2.0F, 3.0F}));
    EXPECT_TRUE(queued.enqueued.has_value());
    EXPECT_FALSE(rejection_was_queued);
}

TEST(HttpServer, RejectsMalformedInferenceJsonWithoutQueueingRequest)
{
    inferserve::RequestAdmission admission(1);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    const std::string response = post_infer(server.port(), "{\"input\":[1.5,,3.0]}");
    inferserve::Request queued(inferserve::RequestId(0), {});
    const bool was_queued = admission.try_pop(queued);
    server.stop();
    server_thread.join();

    EXPECT_NE(response.find("HTTP/1.1 400 Bad Request"), std::string::npos);
    EXPECT_NE(response.find("invalid inference input"), std::string::npos);
    EXPECT_FALSE(was_queued);
}

TEST(HttpServer, ExposesRuntimeMetricsSnapshot)
{
    inferserve::RuntimeMetrics metrics;
    metrics.record_queue_wait(std::chrono::nanoseconds(120));
    metrics.record_queue_wait(std::chrono::nanoseconds(80));
    metrics.record_dispatched_batch(2);
    metrics.record_dispatched_batch(2);
    metrics.record_dispatched_batch(4);
    metrics.record_execution(std::chrono::nanoseconds(900));
    metrics.record_rejection();

    inferserve::CompletionRegistry registry(4, std::chrono::minutes(1));
    inferserve::RequestAdmission admission(1, &metrics, &registry);
    inferserve::HttpServer server(admission, 0, &registry, &metrics);
    std::thread server_thread([&server] { server.run(); });

    const std::string response = get_response(
        server.port(), "GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n");
    server.stop();
    server_thread.join();

    EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(response.find("\"queue_wait_samples\":2"), std::string::npos);
    EXPECT_NE(response.find("\"queue_wait_total_ns\":200"), std::string::npos);
    EXPECT_NE(response.find("\"dispatched_batch_counts\":{\"2\":2,\"4\":1}"), std::string::npos);
    EXPECT_NE(response.find("\"execution_samples\":1"), std::string::npos);
    EXPECT_NE(response.find("\"execution_total_ns\":900"), std::string::npos);
    EXPECT_NE(response.find("\"admission_rejected_requests\":1"), std::string::npos);
}

TEST(HttpServer, MetricsEndpointReportsUnavailableWithoutRuntimeMetrics)
{
    inferserve::RequestAdmission admission(1);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    const std::string response = get_response(
        server.port(), "GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n");
    server.stop();
    server_thread.join();

    EXPECT_NE(response.find("HTTP/1.1 503 Service Unavailable"), std::string::npos);
    EXPECT_NE(response.find("metrics unavailable"), std::string::npos);
}

TEST(HttpServer, RejectedRequestsDoNotEvictPollableCompletionResults)
{
    inferserve::CompletionRegistry registry(1, std::chrono::minutes(1));
    inferserve::RequestAdmission admission(1, nullptr, &registry);
    inferserve::HttpServer server(admission, 0, &registry);
    std::thread server_thread([&server] { server.run(); });

    const std::string body = "{\"input\":[1.5,-2,3]}";
    const std::string first_response = post_infer(server.port(), body);

    inferserve::Request completed(inferserve::RequestId(0), {});
    const bool dequeued = admission.try_pop(completed);
    if (dequeued) {
        registry.record_terminal(completed.id, inferserve::Status::Success);
    }

    const std::string second_response = post_infer(server.port(), body);
    const std::string rejected_response = post_infer(server.port(), body);

    const auto retained_completion = registry.get(inferserve::RequestId(1));
    const auto rejected_completion = registry.get(inferserve::RequestId(3));

    server.stop();
    server_thread.join();

    EXPECT_NE(first_response.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_TRUE(dequeued);
    EXPECT_NE(second_response.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_NE(rejected_response.find("HTTP/1.1 503 Service Unavailable"), std::string::npos);
    ASSERT_TRUE(retained_completion.has_value());
    ASSERT_TRUE(retained_completion->status.has_value());
    EXPECT_EQ(*retained_completion->status, inferserve::Status::Success);
    EXPECT_FALSE(rejected_completion.has_value());
}

TEST(HttpServer, ReportsCompletionRegistryStates)
{
    inferserve::CompletionRegistry registry(4, std::chrono::minutes(1));
    inferserve::RequestAdmission admission(1, nullptr, &registry);
    inferserve::HttpServer server(admission, 0, &registry);
    std::thread server_thread([&server] { server.run(); });

    const std::string inference = post_infer(
        server.port(), "{\"input\":[1.5,-2,3]}");
    EXPECT_NE(inference.find("HTTP/1.1 202 Accepted"), std::string::npos);

    const std::string pending = get_response(
        server.port(),
        "GET /results/1 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(pending.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_NE(pending.find("\"request_id\":1"), std::string::npos);
    EXPECT_NE(pending.find("\"state\":\"pending\""), std::string::npos);

    registry.record_terminal(inferserve::RequestId(2), inferserve::Status::Success);
    const std::string success = get_response(
        server.port(),
        "GET /results/2 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(success.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(success.find("\"state\":\"terminal\""), std::string::npos);
    EXPECT_NE(success.find("\"status\":\"success\""), std::string::npos);
    EXPECT_EQ(success.find("\"output\""), std::string::npos);

    registry.record_terminal(
        inferserve::RequestId(3),
        inferserve::Status::BackendError,
        "backend error");
    const std::string failure = get_response(
        server.port(),
        "GET /results/3 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(failure.find("HTTP/1.1 502 Bad Gateway"), std::string::npos);
    EXPECT_NE(failure.find("\"status\":\"backend_error\""), std::string::npos);
    EXPECT_NE(failure.find("\"error\":\"backend error\""), std::string::npos);

    const std::string unknown = get_response(
        server.port(),
        "GET /results/999 HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_NE(unknown.find("HTTP/1.1 404 Not Found"), std::string::npos);
    EXPECT_NE(unknown.find("\"request_id\":999"), std::string::npos);
    EXPECT_NE(unknown.find("\"state\":\"unknown\""), std::string::npos);

    inferserve::Request queued(inferserve::RequestId(0), {});
    (void)admission.try_pop(queued);
    server.stop();
    server_thread.join();
}

TEST(HttpServer, RejectsRequestBodyLargerThanOneMiB)
{
    inferserve::RequestAdmission admission(1);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    constexpr std::size_t oversized_body_length = 1024 * 1024 + 1;
    const std::string request =
        "POST /infer HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
        std::to_string(oversized_body_length) + "\r\n\r\n";
    const std::string response = get_response(server.port(), request);
    server.stop();
    server_thread.join();

    EXPECT_NE(response.find("HTTP/1.1 413 Payload Too Large"), std::string::npos);
}

TEST(HttpServer, ReportsAdmissionShutdownSeparatelyFromQueueSaturation)
{
    inferserve::RequestAdmission admission(1);
    admission.shutdown();
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    const std::string response = post_infer(server.port(), "{\"input\":[1.5,-2,3]}");
    server.stop();
    server_thread.join();

    EXPECT_NE(response.find("HTTP/1.1 503 Service Unavailable"), std::string::npos);
    EXPECT_NE(response.find("server is shutting down"), std::string::npos);
    EXPECT_EQ(response.find("request was not accepted"), std::string::npos);
}

TEST(HttpServer, StalledClientDoesNotBlockFollowingClient)
{
    inferserve::RequestAdmission admission(2);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    const int stalled_client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (stalled_client < 0) {
        server.stop();
        server_thread.join();
        FAIL() << "could not create stalled client socket";
        return;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(server.port());
    if (::connect(stalled_client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(stalled_client);
        server.stop();
        server_thread.join();
        FAIL() << "could not connect stalled client";
        return;
    }

    const std::string partial_request = "GET /health HTTP/1.1\r\nHost: localhost\r\n";
    if (::send(stalled_client, partial_request.data(), partial_request.size(), 0) !=
        static_cast<ssize_t>(partial_request.size())) {
        ::close(stalled_client);
        server.stop();
        server_thread.join();
        FAIL() << "could not send partial request";
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const int valid_client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (valid_client < 0) {
        server.stop();
        ::close(stalled_client);
        server_thread.join();
        FAIL() << "could not create valid client socket";
        return;
    }
    if (::connect(valid_client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(valid_client);
        server.stop();
        ::close(stalled_client);
        server_thread.join();
        FAIL() << "could not connect valid client";
        return;
    }

    const std::string health_request = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const ssize_t sent = ::send(valid_client, health_request.data(), health_request.size(), 0);
    pollfd response_ready{valid_client, POLLIN, 0};
    const int ready = sent == static_cast<ssize_t>(health_request.size())
        ? ::poll(&response_ready, 1, 1000)
        : -1;
    std::string response;
    if (ready > 0) {
        char buffer[512];
        ssize_t received = 0;
        while ((received = ::recv(valid_client, buffer, sizeof(buffer), 0)) > 0) {
            response.append(buffer, static_cast<std::size_t>(received));
        }
    }

    ::close(valid_client);
    server.stop();
    ::close(stalled_client);
    server_thread.join();

    EXPECT_EQ(sent, static_cast<ssize_t>(health_request.size()));
    EXPECT_GT(ready, 0);
    EXPECT_NE(response.find("HTTP/1.1 200 OK"), std::string::npos);
}

TEST(HttpServer, RequestDeadlineReleasesAllClientWorkers)
{
    inferserve::RequestAdmission admission(2);
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&server] { server.run(); });

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(server.port());

    std::vector<int> stalled_clients;
    const std::string partial_request = "GET /health HTTP/1.1\r\nHost: localhost\r\n";
    bool stalled_clients_ready = true;
    for (std::size_t index = 0; index < 4; ++index) {
        const int client = ::socket(AF_INET, SOCK_STREAM, 0);
        if (client < 0 ||
            ::connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
            ::send(client, partial_request.data(), partial_request.size(), 0) !=
                static_cast<ssize_t>(partial_request.size())) {
            if (client >= 0) {
                ::close(client);
            }
            stalled_clients_ready = false;
            break;
        }
        stalled_clients.push_back(client);
    }
    if (!stalled_clients_ready) {
        for (const int client : stalled_clients) {
            ::close(client);
        }
        server.stop();
        server_thread.join();
        FAIL() << "could not establish four incomplete HTTP requests";
        return;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int valid_client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (valid_client < 0 ||
        ::connect(valid_client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        if (valid_client >= 0) {
            ::close(valid_client);
        }
        for (const int client : stalled_clients) {
            ::close(client);
        }
        server.stop();
        server_thread.join();
        FAIL() << "could not connect valid client";
        return;
    }

    const std::string health_request = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const ssize_t sent = ::send(valid_client, health_request.data(), health_request.size(), 0);
    const auto request_started = std::chrono::steady_clock::now();
    pollfd health_response{valid_client, POLLIN, 0};
    const int ready_before_deadline = sent == static_cast<ssize_t>(health_request.size())
        ? ::poll(&health_response, 1, 1000)
        : -1;
    const int ready_after_deadline = ready_before_deadline == 0
        ? ::poll(&health_response, 1, 3000)
        : -1;
    const auto request_elapsed = std::chrono::steady_clock::now() - request_started;
    std::string health;
    if (ready_after_deadline > 0) {
        health = read_socket_response(valid_client, 1000);
    }

    std::vector<std::string> timeout_responses;
    for (const int client : stalled_clients) {
        timeout_responses.push_back(read_socket_response(client, 1000));
        ::close(client);
    }
    ::close(valid_client);
    server.stop();
    server_thread.join();

    EXPECT_EQ(sent, static_cast<ssize_t>(health_request.size()));
    EXPECT_EQ(ready_before_deadline, 0);
    EXPECT_GT(ready_after_deadline, 0);
    EXPECT_GE(request_elapsed, std::chrono::milliseconds(1800));
    EXPECT_NE(health.find("HTTP/1.1 200 OK"), std::string::npos);
    ASSERT_EQ(timeout_responses.size(), 4U);
    for (const std::string& response : timeout_responses) {
        EXPECT_NE(response.find("HTTP/1.1 408 Request Timeout"), std::string::npos);
    }
}

TEST(HttpServer, EndToEndInferenceRunsThroughOnnxBackend)
{
    const auto previous_handler = std::signal(SIGUSR1, request_shutdown);
    ASSERT_NE(previous_handler, SIG_ERR);
    shutdown_requested.store(false, std::memory_order_relaxed);
    RecordingOnnxBackend backend(INFERSERVE_TEST_DYNAMIC_BATCH_MODEL_PATH);
    std::future<inferserve::InferenceResults> inference_result = backend.result();
    inferserve::ServerRuntime server(backend, 0);
    std::thread server_thread([&] { server.run(&shutdown_requested); });

    const std::string http_response = post_infer(server.port(), "{\"input\":[1.5,-2.25]}");
    const bool inference_completed = inference_result.wait_for(std::chrono::seconds(2)) ==
                                     std::future_status::ready;
    inferserve::InferenceResults outputs;
    if (inference_completed) {
        outputs = inference_result.get();
    }
    const auto metrics_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (server.metrics().execution_samples == 0 &&
           std::chrono::steady_clock::now() < metrics_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const std::string metrics_response = get_response(
        server.port(), "GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n");

    const int signal_result = ::pthread_kill(server_thread.native_handle(), SIGUSR1);
    server_thread.join();
    std::signal(SIGUSR1, previous_handler);

    EXPECT_EQ(signal_result, 0);
    EXPECT_NE(http_response.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_NE(http_response.find("{\"request_id\":1}"), std::string::npos);
    ASSERT_TRUE(inference_completed);
    ASSERT_EQ(outputs.size(), 1U);
    EXPECT_EQ(outputs.front(), (inferserve::Data{1.5F, -2.25F}));
    EXPECT_NE(metrics_response.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(metrics_response.find("\"execution_samples\":1"), std::string::npos);
}

TEST(HttpServer, RuntimeWorkerCountAllowsConcurrentInference)
{
    const auto previous_handler = std::signal(SIGUSR1, request_shutdown);
    ASSERT_NE(previous_handler, SIG_ERR);
    shutdown_requested.store(false, std::memory_order_relaxed);
    ConcurrentRuntimeBackend backend;
    std::future<void> two_workers_entered = backend.two_workers_entered();
    inferserve::ServerRuntime server(backend, 0, 1, std::chrono::milliseconds::zero(), 2);
    std::thread server_thread([&] { server.run(&shutdown_requested); });

    const std::string first = post_infer(server.port(), "{\"input\":[1.0]}");
    const std::string second = post_infer(server.port(), "{\"input\":[2.0]}");
    const bool concurrent = two_workers_entered.wait_for(std::chrono::seconds(2)) ==
                            std::future_status::ready;
    backend.release();
    const int signal_result = ::pthread_kill(server_thread.native_handle(), SIGUSR1);
    server_thread.join();
    std::signal(SIGUSR1, previous_handler);

    EXPECT_EQ(signal_result, 0);
    EXPECT_NE(first.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_NE(second.find("HTTP/1.1 202 Accepted"), std::string::npos);
    EXPECT_TRUE(concurrent);
    EXPECT_EQ(backend.maximum_active(), 2U);
}

TEST(HttpServer, SignalFlagStopsServerWhileClientRequestIsIncomplete)
{
    const auto previous_handler = std::signal(SIGUSR1, request_shutdown);
    ASSERT_NE(previous_handler, SIG_ERR);
    shutdown_requested.store(false, std::memory_order_relaxed);

    inferserve::RequestAdmission admission(1);
    inferserve::HttpServer server(admission, 0);
    std::promise<void> server_stopped;
    std::future<void> stopped = server_stopped.get_future();
    std::thread server_thread([&] {
        server.run(&shutdown_requested);
        server_stopped.set_value();
    });

    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    if (client < 0) {
        server.stop();
        server_thread.join();
        std::signal(SIGUSR1, previous_handler);
        FAIL() << "could not create test client socket";
        return;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(server.port());
    if (::connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        ::close(client);
        server.stop();
        server_thread.join();
        std::signal(SIGUSR1, previous_handler);
        FAIL() << "could not connect to HTTP server";
        return;
    }

    const std::string partial_request =
        "POST /infer HTTP/1.1\r\nHost: localhost\r\nContent-Length: 20\r\n\r\n";
    const ssize_t sent = ::send(client, partial_request.data(), partial_request.size(), 0);
    if (sent != static_cast<ssize_t>(partial_request.size())) {
        ::close(client);
        server.stop();
        server_thread.join();
        std::signal(SIGUSR1, previous_handler);
        FAIL() << "could not send partial HTTP request";
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int signal_result = ::pthread_kill(server_thread.native_handle(), SIGUSR1);

    const bool exited_on_signal = stopped.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    if (!exited_on_signal) {
        server.stop();
    }
    ::shutdown(client, SHUT_RDWR);
    ::close(client);
    server_thread.join();
    std::signal(SIGUSR1, previous_handler);

    EXPECT_EQ(signal_result, 0);
    EXPECT_TRUE(exited_on_signal);
}

}  // namespace
